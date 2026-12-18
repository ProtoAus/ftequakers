#!/usr/bin/env python3
"""Build the real Vulkan pipeline lookup, bind and world prediction against a fake driver.

CPATH=<Vulkan SDK include> python3 tools/test_vk_source_world_warm.py
No running client, game data or GPU needed.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ENGINE = Path(__file__).resolve().parents[1] / 'engine'
SOURCE = (ENGINE / 'vk/vk_backend.c').read_text()
INIT = (ENGINE / 'vk/vk_init.c').read_text()
PASS = INIT[INIT.index('VkResult VK_TryGetRenderPass('):INIT.index('void VK_DoPresent(struct vkframe *theframe)\n{')]
assert 'err = VK_TryGetRenderPass(i, &pipeCreateInfo.renderPass);\n\tif (err)\n\t\treturn err;' in SOURCE


# A normal game-input frame between sign-on packets must leave the plaque
# up for warm-up. The isolated driver below cannot exercise the screen loop.
assert 'if (!scr_loadingpumping && (Sys_DoubleTime() - scr_disabled_time > 60 || Key_Dest_Has(~kdm_game)))' in INIT


def section(start, stop):
    pos = SOURCE.index(start)
    return SOURCE[pos:SOURCE.index(stop, pos)]


PROJECTION = INIT[INIT.index('if (r_projection.ival == PROJ_STANDARD)', INIT.index('static qboolean VK_R_RenderScene_Cubemap(')):]
PROJECTION = PROJECTION[:PROJECTION.index('facemask = 0;')]

fixture = r'''
#include "quakedef.h"
#include "vkrenderer.h"
#include "glquake.h"
#include "shader.h"
#include <assert.h>
#include <stdlib.h>
#include <strings.h>
#include <setjmp.h>
#undef Q_strncasecmp
#define Q_strncasecmp strncasecmp
#undef Z_Malloc
#define Z_Malloc(n) calloc(1,n)
#undef BZ_Malloc
#define BZ_Malloc(n) malloc(n)
#undef BZF_Malloc
#define BZF_Malloc(n) malloc(n)
#undef BZ_Free
#define BZ_Free(p) free(p)
#undef Sys_Error
#define Sys_Error(...) longjmp(fatal, 1)
#undef vkCmdBindPipeline
#define vkCmdBindPipeline(cmd, point, pipe) do { assert(pipe); ++binds; } while (0)
#undef r_refdef
#define r_refdef scene
static struct { unsigned int flipcull; } scene;
static struct {
    struct { VkPipeline activepipeline; } rc;
    unsigned int modepermutation, forcebeflags;
    backendmode_t mode;
    program_t *programfixedemu[2];
    shader_t *curshader;
    qboolean shadowpass;
} shaderstate;
#undef r2d_coverage
#define r2d_coverage 0
#undef vk
#define vk mock_device
static struct vulkaninfo_s mock_device;
#undef vkCreateRenderPass
#undef DebugSetName
#define DebugSetName(...) ((void)0)
#define vkCreateRenderPass(dev, info, alloc, output) mock_pass(info, output)
static unsigned pass_attempts;
static VkResult mock_pass(const VkRenderPassCreateInfo *info, VkRenderPass *out)
{
    assert(info->attachmentCount && info->subpassCount);
    *out = (VkRenderPass)123; // not defined on failure, must not enter the pass cache
    return ++pass_attempts == 1 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
}
''' + PASS + r'''
cvar_t r_fog_progless, r_reflectmultisample, r_alphacoverage, r_linearblend, r_reflectcube, vk_source_world_warm, r_glsl_warm, r_mapready_predict, r_dither;
cvar_t r_xflip, v_gamma, v_contrast, v_contrastboost, v_brightness, v_shadows;
static model_t world;
unsigned int r_numshaders;
shader_t **r_shaders;
cvar_t vk_prop_cache, r_halfrate;
static double now, clockstep = 0.25;
static qboolean main_thread;
#undef cl
#define cl mock_client
static struct { model_t *worldmodel; fogstate_t fog[FOGTYPE_COUNT]; } mock_client;
entity_t r_worldentity;
#undef Q_snprintfz
#define Q_snprintfz snprintf
#undef Q_strncpyz
#define Q_strncpyz(d, s, n) snprintf(d, n, "%s", s)
static program_t sunvariant, sky, flakes, sprite, twice, motes;
#undef Cvar_FindVar
#define Cvar_FindVar(name) NULL
static char sunname[512];
static int sunlookups;
program_t *Shader_FindGeneric(char *name, int qrtype)
{
    assert(qrtype == QR_VULKAN);
    if (!strcmp(name, "vmt/skyface")) return sky.vert ? &sky : NULL;
    if (!strcmp(name, "ftesurf_snow")) return flakes.vert ? &flakes : NULL;
    if (!strcmp(name, "defaultsprite")) return sprite.vert ? &sprite : NULL;
    if (!strcmp(name, "defaultsprite#TWICE")) return twice.vert ? &twice : NULL;
    if (!strcmp(name, "ftesurf_motes#GAIN=1")) return motes.vert ? &motes : NULL;
    Q_strncpyz(sunname, name, sizeof(sunname));
    ++sunlookups;
    return sunvariant.vert ? &sunvariant : NULL;
}
void Shader_ReleaseGeneric(program_t *prog) { assert(prog == &sunvariant || prog == &sky || prog == &flakes || prog==&sprite || prog==&twice || prog==&motes); }
#undef qrenderer
#define qrenderer QR_VULKAN
#undef Sys_IsMainThread
#define Sys_IsMainThread() main_thread
#undef Sys_DoubleTime
#define Sys_DoubleTime() (now += clockstep)
static int cards, finishes, lose_on_draw;
void SCR_ShaderPrep(const char *phase, int compiled, double elapsed)
{
    assert(!strcmp(phase,"vulkan") && !compiled && !elapsed && cards == finishes);
    cards++;
    if (lose_on_draw) vk.devicelost = true;
}
void SCR_ShaderPrepDone(double elapsed)
{
    assert(cards == finishes+1 && elapsed >= 0);
    finishes++;
}
#undef Con_Printf
#define Con_Printf(...) printf(__VA_ARGS__)
#undef Con_DPrintf
#define Con_DPrintf(...) printf(__VA_ARGS__)
cvar_t r_spikes, r_projection, ffov, scr_fov;
static int reloads;
#define Shader_NeedReload(all) (++reloads)
static qboolean custom_projection(void)
{
    ''' + PROJECTION + r'''
    return true;
}
#define VK_SourceSceneFloat(gamma) (gamma)
#define V_UseSceneGamma() false
static unsigned creates, binds, private_caches;
static jmp_buf fatal;
static VkResult status;
static VkResult BE_CreatePipeline(program_t *p, unsigned int flags, unsigned int bits, unsigned int perm, VkPipeline *out, qboolean quiet, VkPipelineCache cache)
{
    assert(p && p->vert && p->frag);
    (void)flags; (void)bits; (void)perm; (void)quiet;
    if (cache) ++private_caches;
    ++creates;
    *out = status ? VK_NULL_HANDLE : (VkPipeline)(uintptr_t)creates;
    return status;
}
''' + section('#define PERMUTATION_BEM_VR', '#undef BE_Init') + section(
    'static int BE_PipelineRenderPass(', '// quiet: a warm-up worker thread.') + section(
    'static struct pipeline_s *BE_AddPipeline(', 'static void BE_SetupTextureDescriptor(') + section(
    'static qboolean VKBE_SourceSunProgramIs(', 'cvar_t vk_source_world_warm =') + r'''
#ifdef RTLIGHTS
''' + section('static qboolean VKBE_SourceSunOpaque(const batch_t *batch, const shader_t *shader, const program_t *program, unsigned int bits)\n{',
    '#endif') + r'''
#endif
static qboolean sun_expected;
static qboolean VKBE_WarmExpectsSun(void) { return sun_expected; }
''' + section('cvar_t vk_source_world_warm_threads', '#ifdef RTLIGHTS\nstatic qboolean VKBE_SourceSunOpaque(const batch_t *batch, const shader_t *shader, const program_t *program, unsigned int bits);') + r'''
static int thread_starts;
void *Sys_CreateThread(char *name, int (*func)(void *), void *args, int priority, int stacksize)
{
    (void)name; (void)priority; (void)stacksize;
    ++thread_starts;
    func(args);  // run inline: the fixture's fake driver and clock are single-threaded
    return (void *)1;
}
void Sys_WaitOnThread(void *thread) { assert(thread); }
static unsigned cache_creates, cache_merges, cache_destroys, cache_fail;
static VKAPI_ATTR VkResult VKAPI_CALL mock_create_cache(VkDevice d, const VkPipelineCacheCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineCache *out)
{
    (void)d; (void)ci; (void)a;
    if (cache_fail) return VK_ERROR_OUT_OF_HOST_MEMORY;
    *out = (VkPipelineCache)(uintptr_t)(1000 + ++cache_creates);
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mock_merge_caches(VkDevice d, VkPipelineCache dst, uint32_t n, const VkPipelineCache *src)
{
    (void)d; assert(dst && n == 1 && *src); cache_merges++;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mock_destroy_cache(VkDevice d, VkPipelineCache c, const VkAllocationCallbacks *a)
{
    (void)d; (void)a; assert(c); cache_destroys++;
}
PFN_vkCreatePipelineCache vkCreatePipelineCache = mock_create_cache;
PFN_vkMergePipelineCaches vkMergePipelineCaches = mock_merge_caches;
PFN_vkDestroyPipelineCache vkDestroyPipelineCache = mock_destroy_cache;
static unsigned cache_reads;
static VKAPI_ATTR VkResult VKAPI_CALL mock_cache_data(VkDevice d, VkPipelineCache c, size_t *size, void *data)
{
    (void)d; assert(c); cache_reads++;
    if (data) memset(data, 0x5a, *size); else *size = 64;
    return VK_SUCCESS;
}
PFN_vkGetPipelineCacheData vkGetPipelineCacheData = mock_cache_data;
char *VK_VKErrorToString(VkResult err) { (void)err; return "error"; }
''' + section('static int VKBE_WarmSourcePipeline(', '#ifdef RTLIGHTS\n// VKBE_RecordSourceSun') + section(
    '// Like GL prediction', '\n#ifdef RTLIGHTS\nstatic qboolean VKBE_SourceSunOpaque(const batch_t *batch, const shader_t *shader, const program_t *program, unsigned int bits)\n{') + r'''
static program_t p;
static shader_t s;
static texnums_t t;
static image_t image;
static void clear(void)
{
    while (p.pipelines)
    {
        struct pipeline_s *next = p.pipelines->next;
        free(p.pipelines);
        p.pipelines = next;
    }
}
int main(void)
{
    batch_t batch = {0};
    const unsigned int target = PERMUTATION_BEM_FP16 | PERMUTATION_BEM_MULTISAMPLE;
    const unsigned int bits = SBITS_MISC_DEPTHWRITE;
    const unsigned int tex = PERMUTATION_BUMPMAP | PERMUTATION_REFLECTCUBEMASK;
    const unsigned int perm = tex | PERMUTATION_FOG | PERMUTATION_SOURCE_CUTOUT_COVERAGE;
    ffov.string = "";
    scr_fov.value = 90;
    r_projection.ival = PROJ_STANDARD;
    assert(!custom_projection() && !reloads);
    scr_fov.value = 100;
    assert(!custom_projection() && !reloads);
    r_projection.ival = PROJ_FISHEYE;
    assert(custom_projection() && reloads == 1 && ffov.value == 100);
    assert(custom_projection() && reloads == 1);
    r_spikes.ival = 2;
    s.remapto = batch.shader = &s;
    s.flags = SHADER_CULL_FRONT | SHADER_NODLIGHT;
    s.numpasses = 1;
    s.passes[0].shaderbits = bits;
    s.defaulttextures = &t;
    s.passes[0].prog = &p;
    p.vert = p.frag = (VkShaderModule)1;
    p.name = "vmt/lightmapped#MASK=0.5";
    p.stockvkprogram = p.sourcecutoutcoverage = true;
    p.supportedpermutations = tex | PERMUTATION_FOG;
    r_alphacoverage.ival = r_reflectcube.ival = 1;
    t.bump = t.reflectcube = t.fullbright = &image;
    image.status = TEX_LOADED;
    shaderstate.rc.activepipeline = (VkPipeline)1234;
    status = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(VKBE_WarmSourceBatch(&batch, target, SHADER_CULL_FLIP, true, false, false) == -1);
    assert(!p.pipelines && creates == 1 && !binds && shaderstate.rc.activepipeline == (VkPipeline)1234);
    status = VK_SUCCESS;
    assert(VKBE_WarmSourceBatch(&batch, target, SHADER_CULL_FLIP, true, false, false) == 1);
    assert(!VKBE_WarmSourceBatch(&batch, target, SHADER_CULL_FLIP, true, false, false));
    assert(creates == 2 && !binds && shaderstate.rc.activepipeline == (VkPipeline)1234);
    assert(BE_FindPipeline(&p, SHADER_CULL_BACK, bits, target | perm) == p.pipelines);
    scene.flipcull = SHADER_CULL_FLIP;
    shaderstate.modepermutation = target;
    assert(p.pipelines->reportwarm);
    BE_BindPipeline(&p, s.flags, bits, perm, false);
    assert(!p.pipelines->reportwarm);
    BE_BindPipeline(&p, s.flags, bits, perm, false);
    assert(binds == 1 && creates == 2 && shaderstate.rc.activepipeline == p.pipelines->pipeline);
    // A wrong fog, format, blend or cull prediction can never be used for a draw.
    assert(!BE_FindPipeline(&p, SHADER_CULL_BACK, bits, target | (perm ^ PERMUTATION_FOG)));
    assert(!BE_FindPipeline(&p, SHADER_CULL_BACK, bits, perm));
    assert(!BE_FindPipeline(&p, SHADER_CULL_BACK, 0, target | perm));
    assert(!BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, target | perm));
    s.materialnofog = true;
    r_reflectcube.ival = 0;
    assert(VKBE_WarmSourceBatch(&batch, 0, 0, true, false, false) == 1);
    assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, PERMUTATION_BUMPMAP));
    s.passes[0].shaderbits |= SBITS_SRCBLEND_SRC_ALPHA;
    assert(!VKBE_WarmSourceBatch(&batch, target, 0, false, false, false));
    s.passes[0].shaderbits = bits;
    p.name = "vmt/lightmapped_propsun";
    assert(!VKBE_WarmSourceBatch(&batch, target, 0, false, false, false));
    p.name = "vmt/unlit";
    p.stockvkprogram = false;
    assert(!VKBE_WarmSourceBatch(&batch, target, 0, false, false, false));
    p.stockvkprogram = true;
    clear();
    status = VK_ERROR_DEVICE_LOST;
    if (!setjmp(fatal))
    {
        VKBE_WarmSourceBatch(&batch, target, 0, true, false, false);
        assert(!"device loss must not be swallowed");
    }
    assert(!p.pipelines && binds == 1 && creates == 4);
    status = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    BE_BindPipeline(&p, s.flags, bits, perm, true);
    BE_BindPipeline(&p, s.flags, bits, perm, true);
    assert(p.pipelines && !p.pipelines->pipeline && !shaderstate.rc.activepipeline && creates == 5 && binds == 1);
    clear();
    // Real scheduling with a deterministic clock: no work until opted in,
    // no work off the main thread, no new call after the deadline.
    status = VK_SUCCESS;
    vk.device = (VkDevice)1;
    vk.multisamplebits = VK_SAMPLE_COUNT_4_BIT;
    {
        VkRenderPass handle = VK_NULL_HANDLE;
        int index = RP_FULLCLEAR | RP_MULTISAMPLE | RP_FP16;
        assert(VK_TryGetRenderPass(index, &handle) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        assert(!handle && !vk.renderpass[index]);
        assert(!VK_TryGetRenderPass(index, &handle) && handle == (VkRenderPass)123);
        assert(!VK_TryGetRenderPass(index, &handle) && pass_attempts == 2);
    }
    r_dither.ival = r_glsl_warm.ival = 1;
    r_mapready_predict.value = 1;
    cl.worldmodel = &world;
    world.loadstate = MLS_LOADED;
    world.engineflags = MDLF_SOURCEBSP;
    world.batches[SHADER_SORT_OPAQUE] = &batch;
    main_thread = true;
    VKBE_SourceWorldMapActive();
    vk_source_world_warm.ival = 1;
    main_thread = false;
    VKBE_SourceWorldMapActive();
    main_thread = true;
    VKBE_SourceWorldMapActive(); // minimized before first swapchain
    vk.backbuf_count = 3;
    vk.neednewswapchain = true;
    VKBE_SourceWorldMapActive();
    vk.neednewswapchain = false;
    vk.devicelost = true;
    VKBE_SourceWorldMapActive();
    vk.devicelost = false;
    r_mapready_predict.value = 0;
    VKBE_SourceWorldMapActive();
    r_mapready_predict.value = 0.5f;
    r_glsl_warm.ival = 0;
    VKBE_SourceWorldMapActive();
    assert(creates == 5 && now == 0 && cards == 0);
    r_glsl_warm.ival = 1;
    lose_on_draw = 1;
    VKBE_SourceWorldMapActive();
    assert(creates == 5 && now == 0 && cards == 1 && finishes == 1);
    lose_on_draw = vk.devicelost = false;
    vk_source_world_warm.ival = 2;
    s.materialnofog = false;
    // The fake clock reads 0.25 s later each call; a queued job reads it twice. One second covers
    // queueing both keys and the clear compile, and stops the fog one from starting.
    r_mapready_predict.value = 1;
    VKBE_SourceWorldMapActive();
    assert(creates == 6 && binds == 1 && !shaderstate.rc.activepipeline);
    assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, target | PERMUTATION_BUMPMAP | PERMUTATION_SOURCE_CUTOUT_COVERAGE));
    r_mapready_predict.value = 1;
    vk_source_world_warm.ival = 1;
    VKBE_SourceWorldMapActive();
    assert(creates == 6);
    vk_source_world_warm.ival = 2;
    VKBE_SourceWorldMapActive();
    assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, target | PERMUTATION_FOG | PERMUTATION_BUMPMAP | PERMUTATION_SOURCE_CUTOUT_COVERAGE));
    assert(creates == 7 && binds == 1 && !shaderstate.rc.activepipeline);
    clear();
    p.sourcelinearblend = true;
    r_linearblend.ival = 1;
    s.passes[0].shaderbits = SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
    world.batches[SHADER_SORT_OPAQUE] = NULL;
    world.batches[SHADER_SORT_BLEND] = &batch;
    r_mapready_predict.value = 2;
    VKBE_SourceWorldMapActive();
    assert(creates == 9 && binds == 1 && cards == 5 && finishes == 5);
    assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, s.passes[0].shaderbits, target | PERMUTATION_BUMPMAP | PERMUTATION_SOURCE_LINEAR_BLEND));
    clear();
    r_mapready_predict.value = 4;
    // A fogged spawn still prepares the clear key first (bhop_canals' start area is clear),
    // then the fog key with the time left. Mode 1 used to stop at the clear one.
    p.sourcelinearblend = false;
    s.passes[0].shaderbits = bits;
    world.batches[SHADER_SORT_BLEND] = NULL;
    world.batches[SHADER_SORT_OPAQUE] = &batch;
    vk_source_world_warm.ival = 1;
    cl.fog[FOGTYPE_AIR].density = 0.5f;
    VKBE_SourceWorldMapActive();
    assert(creates == 11 && p.pipelines && p.pipelines->next && !p.pipelines->next->next);
    // Creation order is the handle the fake driver returns.
    assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, target | PERMUTATION_BUMPMAP | PERMUTATION_SOURCE_CUTOUT_COVERAGE)->pipeline == (VkPipeline)(uintptr_t)10);
    assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, target | PERMUTATION_FOG | PERMUTATION_BUMPMAP | PERMUTATION_SOURCE_CUTOUT_COVERAGE)->pipeline == (VkPipeline)(uintptr_t)11);
    clear();
    // A clear map does not spend the budget on fog in mode 1.
    cl.fog[FOGTYPE_AIR].density = 0;
    VKBE_SourceWorldMapActive();
    assert(creates == 12 && p.pipelines && !p.pipelines->next);
    clear();
    // The sun pass swaps opaque world lightmapped to its _propsun variant with the same key: plain first, then the variant.
    p.name = "vmt/lightmapped#ENVTINT=0.5";
    batch.ent = &r_worldentity;
    s.sort = SHADER_SORT_OPAQUE;
    sunvariant = p;
    sunvariant.pipelines = NULL;
    sun_expected = true;
    VKBE_SourceWorldMapActive();
    assert(sunlookups == 1 && !strcmp(sunname, "vmt/lightmapped_propsun#ENVTINT=0.5") && creates == 14);
    assert(sunvariant.pipelines && p.pipelines && !sunvariant.pipelines->next && !p.pipelines->next);
    assert(sunvariant.pipelines->pipeline == (VkPipeline)(uintptr_t)14 && p.pipelines->pipeline == (VkPipeline)(uintptr_t)13);
    assert(BE_FindPipeline(&sunvariant, SHADER_CULL_FRONT, bits, target | PERMUTATION_BUMPMAP | PERMUTATION_SOURCE_CUTOUT_COVERAGE));
    free(sunvariant.pipelines);
    sunvariant.pipelines = NULL;
    clear();
    // Fogged with the sun: clear, fog, sun fog (the spawn's), sun clear. Four phases need
    // more than the fake clock's one-second budget (0.25 s per reading).
    r_mapready_predict.value = 4;
    cl.fog[FOGTYPE_AIR].density = 0.5f;
    VKBE_SourceWorldMapActive();
    assert(sunlookups == 3 && creates == 18 && sunvariant.pipelines && sunvariant.pipelines->next && !sunvariant.pipelines->next->next);
    assert(BE_FindPipeline(&sunvariant, SHADER_CULL_FRONT, bits, target | PERMUTATION_FOG | PERMUTATION_BUMPMAP | PERMUTATION_SOURCE_CUTOUT_COVERAGE)->pipeline == (VkPipeline)(uintptr_t)17);
    assert(BE_FindPipeline(&sunvariant, SHADER_CULL_FRONT, bits, target | PERMUTATION_BUMPMAP | PERMUTATION_SOURCE_CUTOUT_COVERAGE)->pipeline == (VkPipeline)(uintptr_t)18);
    free(sunvariant.pipelines->next);
    free(sunvariant.pipelines);
    sunvariant.pipelines = NULL;
    cl.fog[FOGTYPE_AIR].density = 0;
    clear();
    // Not without the sun pass, not for unlit, not for a cutout the sun pass leaves alone.
    sun_expected = false;
    VKBE_SourceWorldMapActive();
    assert(sunlookups == 3 && creates == 19 && !sunvariant.pipelines);
    clear();
    sun_expected = true;
    p.name = "vmt/lightmapped#MASK=0.5";
    VKBE_SourceWorldMapActive();
    assert(sunlookups == 3 && creates == 20 && !sunvariant.pipelines);
    clear();
    p.name = "vmt/unlit";
    VKBE_SourceWorldMapActive();
    assert(sunlookups == 3 && creates == 21 && !sunvariant.pipelines);
    clear();
    puts("PASS: speculative creation, retry, exact draw key, no speculative binds, device loss, optional fallback and budget");
    // Threaded: 4 jobs, 4 threads (3 helpers + the main thread), each job compiled once, all linked.
    p.name = "vmt/lightmapped#ENVTINT=0.5";
    sunvariant = p;
    sunvariant.pipelines = NULL;
    cl.fog[FOGTYPE_AIR].density = 0.5f;
    vk_source_world_warm_threads.ival = 4;
    vk.pipelinecache = (VkPipelineCache)(uintptr_t)999;
    VKBE_SourceWorldMapActive();
    assert(thread_starts == 3 && creates == 25 && p.pipelines && p.pipelines->next && !p.pipelines->next->next);
    // Every helper had its own cache (the inline fixture runs all jobs on the first), merged and destroyed.
    assert(cache_creates == 3 && cache_merges == 3 && cache_destroys == 3 && private_caches == 4 && cache_reads == 2);
    assert(sunvariant.pipelines && sunvariant.pipelines->next && !sunvariant.pipelines->next->next);
    free(sunvariant.pipelines->next);
    free(sunvariant.pipelines);
    sunvariant.pipelines = NULL;
    clear();
    vk_source_world_warm_threads.ival = 0;
    cl.fog[FOGTYPE_AIR].density = 0;
    // The link loop (the path the game runs): a failed compile is counted, not cached, and retried by the
    // next warm-up; a lost device is fatal and leaves no queue pointing at the dead stack array.
    p.name = "vmt/lightmapped#ENVTINT=0.5";
    sun_expected = false;
    status = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VKBE_SourceWorldMapActive();
    assert(creates == 26 && !p.pipelines && !vkwarm.job);
    status = VK_SUCCESS;
    VKBE_SourceWorldMapActive();
    assert(creates == 27 && p.pipelines && !p.pipelines->next);
    clear();
    status = VK_ERROR_DEVICE_LOST;
    if (!setjmp(fatal))
    {
        VKBE_SourceWorldMapActive();
        assert(!"device loss in the warm-up must not be swallowed");
    }
    finishes = cards;  // Sys_Error never returns in the game; the fixture's longjmp skipped the card's end
    assert(creates == 28 && !p.pipelines && !vkwarm.job);
    status = VK_SUCCESS;
    assert(VKBE_WarmSourceBatch(&batch, target, 0, false, false, false) == 1 && p.pipelines);
    clear();
    // A world with water: the water program in the main view, then the plain-target reflection (flipped
    // culling) and refraction views of the world's materials; water is not warmed into its own capture.
    {
        static program_t pw;
        static shader_t sw;
        batch_t bw = {0};
        unsigned int before = creates;
        p.name = "vmt/lightmapped";
        pw = p;
        pw.pipelines = NULL;
        pw.name = "vmt/water#DEPTH";
        sw = s;
        sw.remapto = bw.shader = &sw;
        sw.passes[0].prog = &pw;
        sw.flags |= SHADER_HASREFLECT | SHADER_HASREFRACT;
        bw.ent = &r_worldentity;
        batch.next = &bw;
        sun_expected = false;
        r_reflectmultisample.ival = 2;  // the game's default.cfg; the scene is 4x, so reflections are single-sample
        VKBE_SourceWorldMapActive();
        assert(creates == before + 4);
        assert(BE_FindPipeline(&pw, SHADER_CULL_FRONT, bits, target | PERMUTATION_BUMPMAP | PERMUTATION_SOURCE_CUTOUT_COVERAGE) && !pw.pipelines->next);
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, target | PERMUTATION_BUMPMAP | PERMUTATION_SOURCE_CUTOUT_COVERAGE));
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, PERMUTATION_BUMPMAP));
        assert(BE_FindPipeline(&p, SHADER_CULL_BACK, bits, PERMUTATION_BUMPMAP));
        free(pw.pipelines);
        pw.pipelines = NULL;
        clear();
        // "As screen" (-1): the reflection is multisampled, so its key is (and cutout coverage follows it).
        r_reflectmultisample.ival = -1;
        VKBE_SourceWorldMapActive();
        assert(BE_FindPipeline(&p, SHADER_CULL_BACK, bits, PERMUTATION_BEM_MULTISAMPLE | PERMUTATION_BUMPMAP | PERMUTATION_SOURCE_CUTOUT_COVERAGE));
        assert(!BE_FindPipeline(&p, SHADER_CULL_BACK, bits, PERMUTATION_BUMPMAP));
        free(pw.pipelines);
        pw.pipelines = NULL;
        clear();
        // Refraction-only water (hl2_water 1, $forcecheap): no reflection view.
        sw.flags &= ~SHADER_HASREFLECT;
        before = creates;
        VKBE_SourceWorldMapActive();
        assert(creates == before + 3 && !BE_FindPipeline(&p, SHADER_CULL_BACK, bits, PERMUTATION_BEM_MULTISAMPLE | PERMUTATION_BUMPMAP | PERMUTATION_SOURCE_CUTOUT_COVERAGE));
        free(pw.pipelines);
        pw.pipelines = NULL;
        clear();
        // Props need no BSP batch. Fog plus baked colour uses a distinct
        // vertex format, independent of the low permutation mask.
        p.name = "vmt/vertexlit#BUMPCUBE";
        p.supportedpermutations |= PERMUTATION_VC;
        p.sourcelinearblend = true;
        vk_prop_cache.ival = 1;
        s.uses = 1;
        r_numshaders = 1;
        shader_t *loaded[] = {&s};
        r_shaders = loaded;
        sw.flags |= SHADER_HASREFLECT;
        world.batches[SHADER_SORT_OPAQUE] = &bw;
        cl.fog[FOGTYPE_AIR].density = 0.5f;
        r_mapready_predict.value = 10;
        r_reflectmultisample.ival = 2;
        before = creates;
        clockstep=0.125; // full-key census, not the simulated timeout test above
        VKBE_SourceWorldMapActive();
        clockstep=0.25;
        unsigned int plain = PERMUTATION_BUMPMAP | PERMUTATION_FOG;
        unsigned int baked = plain | PERMUTATION_VC | PERMUTATION_VERTEX_COLOUR_UNORM8;
        unsigned int fade = SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
        assert(creates == before + 12); // water twice, three groups of plain, baked, faded, one non-VC fade
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, target | plain));
        assert(!BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, target | plain | PERMUTATION_SOURCE_LINEAR_BLEND));
        assert(BE_FindPipeline(&p, SHADER_CULL_BACK, fade, baked));
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, target | baked));
        assert(!BE_FindPipeline(&p, SHADER_CULL_BACK, fade, baked | PERMUTATION_SOURCE_LINEAR_BLEND));
        assert(BE_FindPipeline(&p, SHADER_CULL_BACK, bits, plain));
        assert(BE_FindPipeline(&p, SHADER_CULL_BACK, bits, baked));
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, baked));
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, target | baked | PERMUTATION_SOURCE_CUTOUT_COVERAGE));
        assert(!BE_FindPipeline(&p, SHADER_CULL_BACK, bits, baked ^ PERMUTATION_VERTEX_COLOUR_UNORM8));
        clear();
        vk_prop_cache.ival = 0;
        assert(VKBE_WarmSourceMaterial(&s, 0, 0, true) == 3);
        assert(!BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, plain | PERMUTATION_VC));
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, baked));
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, baked));
        clear();
        s.uses = 0;
        assert(!VKBE_WarmSourceMaterial(&s, 0, 0, true));
        s.uses = 1;
        p.stockvkprogram = false;
        assert(!VKBE_WarmSourceMaterial(&s, 0, 0, true));
        assert(!p.pipelines && binds == 1);
        p.stockvkprogram = true;
        p.sourcelinearblend = false;
        sky = flakes = p;
        shaderstate.programfixedemu[1] = &p;
        assert(VKBE_WarmCaptureExtras(0, SHADER_CULL_FLIP, true, false) == 2);
        assert(!flakes.pipelines && BE_FindPipeline(&sky, 0, SBITS_MISC_FULLRATE, 0));
        assert(BE_FindPipeline(&p, SHADER_CULL_BACK | SHADER_POLYGONOFFSET,
            SBITS_MISC_FULLRATE | SBITS_SRCBLEND_DST_COLOR | SBITS_DSTBLEND_SRC_COLOR, PERMUTATION_FOG));
        assert(VKBE_WarmCaptureExtras(0, SHADER_CULL_FLIP, true, true) == 1);
        assert(BE_FindPipeline(&flakes, 0, SBITS_MISC_FULLRATE | fade, PERMUTATION_FOG));
        assert(!VKBE_WarmCaptureExtras(0, SHADER_CULL_FLIP, true, true));
        assert(binds == 1);
        free(sky.pipelines); free(flakes.pipelines); clear();
        sky.pipelines = flakes.pipelines = NULL;
        r_halfrate.ival = 1;
        assert(VKBE_WarmCaptureExtras(0, SHADER_CULL_FLIP, true, true) == 3);
        assert(BE_FindPipeline(&sky, 0, 0, 0));
        assert(BE_FindPipeline(&flakes, 0, fade, PERMUTATION_FOG));
        free(sky.pipelines); free(flakes.pipelines); clear();
        puts("PASS: forced fade vs authored alpha, sky, snow, offset decal and capture winding");
        {
            // Cold budget fits one material group: a later shared program
            // gets both capture and main keys before any singleton.
            struct vk_warmjob jobs[VK_WARM_JOBS] = {{0}};
            program_t rare = p;
            shader_t one = s;
            shader_t *list[] = {&one, &s};
            unsigned int scanned = 0;
            rare.refs = 2; p.refs = 3;
            one.remapto = &one; one.prog = &rare;
            sky.vert = flakes.vert = NULL;
            shaderstate.programfixedemu[1] = NULL;
            vkwarm.count=0; vkwarm.job=jobs; vkwarm.deadline=now+1.25;
            r_shaders=list; r_numshaders=2;
            VKBE_WarmVisibleMaterials(target,0,true,true,0,true,&scanned);
            assert(scanned==2 && vkwarm.count==9);
            for (int i=0;i<9;++i) {
                assert(jobs[i].p==&p);
                assert((jobs[i].perm & target)==(i<3 ? target : 0));
                assert(jobs[i].flags==(i>=3 && i<6 ? SHADER_CULL_BACK : SHADER_CULL_FRONT));
            }
            // When no spare pass can fit, both common programs must have
            // the plain main-view fade key. No extra capture/rare variants.
            for (int half=0; half<2; ++half) {
                p.name=half ? "vmt/vertexlit#HALFLAMBERT" : "vmt/vertexlit";
                vkwarm.count=0; scanned=0; vkwarm.deadline=now+1.25;
                VKBE_WarmVisibleMaterials(target,0,true,true,0,true,&scanned);
                assert(scanned==2 && vkwarm.count==10);
                assert(jobs[3].p==&p && jobs[3].bits==fade && jobs[3].perm==(target|plain));
                assert(jobs[3].flags==SHADER_CULL_FRONT);
            }
            p.name="vmt/vertexlit#BUMPCUBE";
            vkwarm.job=NULL; vkwarm.count=0;
            puts("PASS: common unbaked prop fades before queue saturation; shared views before singletons");
        }
        while (pw.pipelines) {
            struct pipeline_s *next = pw.pipelines->next;
            free(pw.pipelines);
            pw.pipelines = next;
        }
        puts("PASS: loaded prop warm-up, flipped capture, main scene, VC and vertex format, unavailable shaders");
        // Brush renderamt on the shared plain world material: keep full-rate
        // and fog, strip depth-write, no authored linear blend or coverage.
        p.name = "vmt/lightmapped";
        p.sourcelinearblend = p.sourcecutoutcoverage = true;
        p.supportedpermutations = PERMUTATION_FOG | PERMUTATION_BUMPMAP;
        r_linearblend.ival = r_alphacoverage.ival = 1;
        s.flags = SHADER_CULL_FRONT;
        s.materialnofog = false;
        s.passes[0].shaderbits = bits | SBITS_MISC_FULLRATE;
        batch.ent = &r_worldentity;
        t.bump = &image;
        unsigned int brush = fade | SBITS_MISC_FULLRATE;
        unsigned int fogkey = target | PERMUTATION_FOG | PERMUTATION_BUMPMAP;
        assert(VKBE_WarmSourceBatch(&batch, target, 0, true, false, false) == 2);
        assert(!VKBE_WarmSourceBatch(&batch, target, 0, true, false, false));
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, brush, fogkey));
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits | SBITS_MISC_FULLRATE, fogkey | PERMUTATION_SOURCE_CUTOUT_COVERAGE));
        assert(!BE_FindPipeline(&p, SHADER_CULL_FRONT, brush, fogkey | PERMUTATION_SOURCE_LINEAR_BLEND));
        t.bump = NULL;
        assert(VKBE_WarmSourceBatch(&batch, target, 0, true, false, false) == 2);
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, brush, target | PERMUTATION_FOG));
        clear();
        assert(VKBE_WarmSourceBatch(&batch, 0, SHADER_CULL_FLIP, true, false, true) == 1);
        assert(VKBE_WarmSourceBatch(&batch, target, 0, false, false, false) == 1);
        p.name = "vmt/lightmapped#ENVTINT=0.5";
        assert(VKBE_WarmSourceBatch(&batch, target, 0, true, false, false) == 1);
        assert(!BE_FindPipeline(&p, SHADER_CULL_FRONT, brush, target | PERMUTATION_FOG));
        puts("PASS: fogged brush fades, bumped and plain, no capture/clear/specialized fanout");
        clear();
        p.name="vmt/twotexture#SCROLL=1";
        s.passes[0].shaderbits = SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE;
        assert(VKBE_WarmSourceMaterial(&s,target,0,true)==1);
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, s.passes[0].shaderbits, target | PERMUTATION_FOG));
        clear();
        {
            struct vk_warmjob jobs[VK_WARM_JOBS] = {{0}};
            p.sourcecutoutcoverage=p.sourcelinearblend=false;
            static program_t flat;
            flat=sprite=twice=motes=p;
            r_halfrate.ival=0;
            shaderstate.programfixedemu[0]=&p;
            shaderstate.programfixedemu[1]=&flat;
            vkwarm.count=0;vkwarm.job=jobs;vkwarm.deadline=now+50;
            r_fog_progless.ival=0;
            VKBE_WarmEffectView(target,0,false);
            assert(vkwarm.count==2 && jobs[0].p==&sprite && jobs[1].p==&twice);
            vkwarm.count=0;r_fog_progless.ival=1;
            VKBE_WarmEffectView(target,0,false);
            assert(vkwarm.count==5 && jobs[3].p==&sprite && jobs[4].p==&twice);
            assert(jobs[0].p==&flat && jobs[0].bits==0x410012 && jobs[0].flags==0x8);
            assert(jobs[1].p==&p && jobs[1].bits==0x400025 && jobs[1].flags==0);
            assert(jobs[2].p==&p && jobs[2].bits==0x410012 && jobs[2].flags==0x8);
            assert(jobs[3].bits==0x400025 && jobs[4].bits==0x400065 && jobs[3].flags==0x48);
            VKBE_WarmEffectView(0,SHADER_CULL_FLIP,true);
            assert(vkwarm.count==10 && jobs[7].flags==0x50 && jobs[9].p==&motes);
            assert(jobs[9].bits==0x400062 && jobs[9].perm==0 && jobs[9].flags==0x40);
            VKBE_WarmEffectView(0,SHADER_CULL_FLIP,true);assert(vkwarm.count==10);
            unsigned int n=0;
            r_shaders=loaded;r_numshaders=1;
            p.name="vmt/vertexlit";
            VKBE_WarmPlainFades(target,0,&n); assert(vkwarm.count==10 && n==1); // no authored blend
            s.passes[0].shaderbits=bits|SBITS_ATEST_GE128;
            vkwarm.deadline=now;VKBE_WarmPlainFades(target,0,&n);assert(n==1);
            vkwarm.deadline=now+10;n=65536;VKBE_WarmPlainFades(target,0,&n);assert(n==65536);
            n=0;VKBE_WarmPlainFades(target,0,&n);
            assert(vkwarm.count==11 && jobs[10].bits==fade && jobs[10].perm==(target|PERMUTATION_FOG));
            assert(!p.pipelines && !sprite.pipelines && !motes.pipelines);
            vkwarm.job=NULL;vkwarm.count=0;
        }
        puts("PASS: non-VC fade, deadline, scan limit, two-texture, stock emitter and fixed capture keys");
        batch.next = NULL;
        r_reflectmultisample.ival = 0;
        clear();
    }
    puts("PASS: clear, then fog if the map starts fogged, then sun variants, only for opaque world lightmapped/transition");
    puts("PASS: water maps add plain-target reflection (flipped) and refraction views, and the water program");
    puts("PASS: threaded queue: helpers started, every job compiled once and linked");
    puts("PASS: queued failures counted and retried; device loss fatal with the queue released");
    return 0;
}
'''

if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'world-warm'
        includes = ['-I' + str(ENGINE / sub) for sub in ('client', 'common', 'gl', 'server', 'vk', 'qclib', 'd3d')]
        subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-DVKQUAKE', '-DMULTITHREAD',
                        '-DCONFIG_FILE_NAME=config_fteqw.h', '-Wall', '-Wextra', '-Werror',
                        '-Wno-missing-field-initializers', *includes,
                        '-x', 'c', '-', '-o', exe, '-lm'], input=fixture, text=True, check=True)
        subprocess.run([exe], check=True)
