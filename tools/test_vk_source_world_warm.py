#!/usr/bin/env python3
"""Build the real Vulkan pipeline lookup, bind and world prediction against a fake driver.
FTESurf Patch 2479: also brush entity batches and their forced fades, the programs added to the list, the main view's
sky, and the queue carrying on after the loading card (deferred helpers, draws taking queued keys, the finish hooks).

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


# FTESurf Patch 2479: where the queue that outlives the loading card is drawn from, stopped and reaped.
def body(text, name):
    pos = text.index(name + ('\n{' if name.endswith(')') else ''))
    return text[pos:text.index('\n}\n', pos)]


bind = body(SOURCE, 'static void BE_BindPipeline(program_t *p, unsigned int shaderflags')
assert bind.index('pipe = BE_FindPipeline(') < bind.index('pipe = VKBE_WarmTake(') < bind.index('pipe = BE_AddPipeline(')
delete = body(SOURCE, 'void VKBE_DeleteProg(program_t *prog)')
assert delete.index('VKBE_WarmForget(prog);') < delete.index('VK_AtFrameEnd(VKBE_ReallyDeleteProg') and 'VKBE_WarmFinish' not in delete
assert 'VKBE_WarmFinish(true);' in body(SOURCE, 'void VKBE_Shutdown(void)').split('\n')[2]
active = body(SOURCE, 'void VKBE_SourceWorldMapActive(void)')
assert active.index('VKBE_WarmFinish(true);') < active.index('if (!VKBE_CanWarmWorld(cl.worldmodel))')
assert 'vkwarm.job = NULL' not in active[active.index('VKBE_WarmRunJobs(&built, &failed);'):]
passes = body(INIT, 'static void VK_DestroyRenderPasses(void)')
assert passes.index('VKBE_WarmFinish(true);') < passes.index('vkDestroyRenderPass(')
shutdown = body(INIT, 'void VK_Shutdown(void)')
assert shutdown.index('VK_DestroyRenderPasses();') < shutdown.index('FS_WriteFile("vulkan.pcache"')
grab = body(INIT, 'qboolean VK_SCR_GrabBackBuffer(void)')
assert grab.index('return true;') < grab.index('VKBE_WarmPoll();') < grab.index('vkph.waitstart')
swap = body(INIT, 'static qboolean VK_CreateSwapChain(void)')
samples = swap[swap.index('oldms = vk.multisamplebits;'):swap.index('rpassflags = RP_PRESENTABLE;')]
assert samples.count('vk.multisamplebits =') == 1 and samples.index('VKBE_WarmFinish(false);') < samples.index('vk.multisamplebits = samples;')
create = body(SOURCE, 'static VkResult BE_CreatePipeline(')
assert 'var = cvars ? cvars[k++] : Shader_FindCvar(name);' in create
assert create.count('Shader_FindCvar') == 1 and 'Cvar_FindVar' not in create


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
#include "com_mesh.h"
#include <assert.h>
#include <stdlib.h>
#include <strings.h>
#include <setjmp.h>
#undef Q_strncasecmp
#define Q_strncasecmp strncasecmp
#undef Z_Malloc
#define Z_Malloc(n) calloc(1,n)
static unsigned queue_allocations;
static void *fixture_alloc(size_t size) {
    void *p = malloc(size);
    assert(p);
    ++queue_allocations;
    return p;
}
#undef BZ_Malloc
#define BZ_Malloc(n) fixture_alloc(n)
#undef BZF_Malloc
#define BZF_Malloc(n) fixture_alloc(n)
#undef BZ_Free
#define BZ_Free(p) do { if (p) { assert(queue_allocations); --queue_allocations; free(p); } } while (0)
#undef BZ_Realloc
#define BZ_Realloc(p, n) realloc(p, n)
#undef Mod_Extradata
#define Mod_Extradata(m) ((m)->meshinfo)
#undef Sys_Error
static char fatal_message[256];
#define Sys_Error(...) do { snprintf(fatal_message, sizeof(fatal_message), __VA_ARGS__); longjmp(fatal, 1); } while (0)
#undef vkCmdBindPipeline
#define vkCmdBindPipeline(cmd, point, pipe) do { assert(pipe); ++binds; } while (0)
#undef r_refdef
#define r_refdef scene
static struct { unsigned int flipcull; } scene;
static struct {
    struct { VkPipeline activepipeline; } rc;
    unsigned int modepermutation, forcebeflags, flags;
    shader_t *depthonly;
    backendmode_t mode;
    program_t *programfixedemu[2];
    shader_t *curshader;
    batch_t *curbatch, dummybatch;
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
cvar_t r_xflip, v_gamma, v_contrast, v_contrastboost, v_brightness, v_shadows, r_hdr_framebuffer;
static model_t world;
unsigned int r_numshaders;
shader_t **r_shaders;
cvar_t vk_prop_cache, r_halfrate, r_speedblur, r_taa;
static double now, clockstep = 0.25;
static qboolean main_thread;
#undef cl
#define cl mock_client
static struct { model_t *worldmodel; fogstate_t fog[FOGTYPE_COUNT]; packet_entities_t *currentpackentities; model_t *model_precache[MAX_PRECACHE_MODELS]; model_t *model_csqcprecache[MAX_CSMODELS]; } mock_client;
sh_config_t sh_config;
cvar_t vk_gpu_skinning;
entity_state_t *cl_baselines;
int cl_baselines_count;
entity_t r_worldentity;
shader_t *shader_draw_fill_trans;
#undef Q_snprintfz
#define Q_snprintfz snprintf
#undef Q_strncpyz
#define Q_strncpyz(d, s, n) snprintf(d, n, "%s", s)
static program_t sunvariant, sky, flakes, sprite, twice, motes, depthprog, flash, flame, blur, blurms, sunglow;
static cvar_t *sun_depth;
#undef Cvar_FindVar
static cvar_t test_cva, test_cvb, mapfog;
static int mapfog_registered;
static cvar_t *mock_findvar(const char *name)
{   // the game's other lookups (r_snow, r_shadows) stay unset, as before
    if (!strcmp(name, "vbsp_fog")) return mapfog_registered ? &mapfog : NULL;
    if (!strcmp(name, "vbsp_sun_depth")) return sun_depth;
    return !strcmp(name, "test_cva") ? &test_cva : !strcmp(name, "test_cvb") ? &test_cvb : NULL;
}
#define Cvar_FindVar mock_findvar
#define Shader_FindCvar mock_findvar
static char sunname[512];
static int sunlookups;
program_t *Shader_FindGeneric(char *name, int qrtype)
{
    assert(qrtype == QR_VULKAN);
    if (!strcmp(name, "vmt/skyface")) return sky.vert ? &sky : NULL;
    if (!strcmp(name, "ftesurf_snow")) return flakes.vert ? &flakes : NULL;
    if (!strcmp(name, "default2d")) return flash.vert ? &flash : NULL;
    if (!strcmp(name, "ftesurf_speedblur")) return &blur;
    if (!strcmp(name, "ftesurf_speedblur_ms")) return &blurms;
    if (!strcmp(name, "ftesurf_flame")) return flame.vert ? &flame : NULL;
    if (!strcmp(name, "vmt/unlit#ADDITIVE#VERTEXCOL#VERTEXALPHA")) return sunglow.vert ? &sunglow : NULL;
    if (!strcmp(name, "defaultsprite")) return sprite.vert ? &sprite : NULL;
    if (!strcmp(name, "defaultsprite#TWICE")) return twice.vert ? &twice : NULL;
    if (!strcmp(name, "ftesurf_motes#GAIN=1")) return motes.vert ? &motes : NULL;
    if (!strcmp(name, "depthonly")) return depthprog.vert ? &depthprog : NULL;
    Q_strncpyz(sunname, name, sizeof(sunname));
    ++sunlookups;
    return sunvariant.vert ? &sunvariant : NULL;
}
void Shader_ReleaseGeneric(program_t *prog) { assert(prog == &sunvariant || prog == &sky || prog == &flakes || prog==&sprite || prog==&twice || prog==&motes || prog==&depthprog || prog==&flash || prog==&flame || prog==&blur || prog==&blurms || prog==&sunglow); }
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
#define VK_SourceSceneFormat(gamma) ((gamma) ? RP_FP16 : 0)
#define V_UseSceneGamma() false
static unsigned creates, binds, private_caches;
static jmp_buf fatal;
static VkResult status;
static VkResult BE_CreatePipeline(program_t *p, unsigned int flags, unsigned int bits, unsigned int perm, VkPipeline *out, qboolean quiet, VkPipelineCache cache, cvar_t *const *cvars)
{
    assert(p && p->vert && p->frag);
    assert(!quiet || cvars);  // a worker never looks cvars up itself
    (void)flags; (void)bits; (void)perm; (void)quiet;
    if (cache) ++private_caches;
    ++creates;
    *out = status ? VK_NULL_HANDLE : (VkPipeline)(uintptr_t)creates;
    return status;
}
static unsigned int vk_latecompiles;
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
// P2479: defer_threads holds each helper until the test runs it (helper_run) or joins it, standing in for a helper
// that is still compiling when the loading card goes; otherwise helpers run inline as they start.
static int defer_threads;
static struct helper { int (*func)(void *); void *args; int ran; } helpers[8];
static int nhelpers;
static void helper_run(struct helper *h)
{
    if (!h->ran) { h->ran = 1; h->func(h->args); }
}
void *Sys_CreateThread(char *name, int (*func)(void *), void *args, int priority, int stacksize)
{
    struct helper *h;
    (void)name; (void)priority; (void)stacksize;
    ++thread_starts;
    assert(nhelpers < 8);
    h = &helpers[nhelpers++];
    h->func = func; h->args = args; h->ran = 0;
    if (!defer_threads)
        helper_run(h);  // run inline: the fixture's fake driver and clock are single-threaded
    return h;
}
static int joins;
void Sys_WaitOnThread(void *thread)
{
    assert(thread);
    ++joins;
    helper_run(thread);
    if (thread == &helpers[nhelpers - 1])
        nhelpers = 0;   // reuse the slots once a warm-up's last helper is joined
}
// One lock, never taken twice: a nested take would deadlock the game.
static int lockheld, mutexes;
void *QDECL Sys_CreateMutex(void) { ++mutexes; return &lockheld; }
qboolean QDECL Sys_LockMutex(void *m) { assert(m == &lockheld && !lockheld); lockheld = 1; return true; }
qboolean QDECL Sys_UnlockMutex(void *m) { assert(m == &lockheld && lockheld); lockheld = 0; return true; }
#undef Sys_Sleep
#define Sys_Sleep(s) assert(!"a draw waited for a helper the fixture cannot run")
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
static unsigned pipeline_destroys;
static VKAPI_ATTR void VKAPI_CALL mock_destroy_pipeline(VkDevice d, VkPipeline pl, const VkAllocationCallbacks *a)
{
    (void)d; (void)a; assert(pl); pipeline_destroys++;
}
PFN_vkDestroyPipeline vkDestroyPipeline = mock_destroy_pipeline;
char *VK_VKErrorToString(VkResult err) { (void)err; return "error"; }
''' + section('static qboolean VKBE_IsRefractProgram(', 'cvar_t vk_gpu_skinning =') + section(
    '/*FTESurf Patch 2487: the materials skeletal models draw posed', '#ifdef RTLIGHTS\n// VKBE_RecordSourceSun') + section(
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
    // P2657: the bind path consults the current target's coverage flag.
    static struct vk_rendertarg scene_target;
    vk.rendertarg = &scene_target;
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
    assert(VKBE_WarmSourceBatch(&batch, target, SHADER_CULL_FLIP, true, false, false, false) == -1);
    assert(!p.pipelines && creates == 1 && !binds && shaderstate.rc.activepipeline == (VkPipeline)1234);
    status = VK_SUCCESS;
    assert(VKBE_WarmSourceBatch(&batch, target, SHADER_CULL_FLIP, true, false, false, false) == 1);
    assert(!VKBE_WarmSourceBatch(&batch, target, SHADER_CULL_FLIP, true, false, false, false));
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
    assert(VKBE_WarmSourceBatch(&batch, 0, 0, true, false, false, false) == 1);
    assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, PERMUTATION_BUMPMAP));
    s.passes[0].shaderbits |= SBITS_SRCBLEND_SRC_ALPHA;
    assert(!VKBE_WarmSourceBatch(&batch, target, 0, false, false, false, false));
    s.passes[0].shaderbits = bits;
    p.name = "vmt/lightmapped_propsun";
    assert(!VKBE_WarmSourceBatch(&batch, target, 0, false, false, false, false));
    p.name = "vmt/unlit";
    p.stockvkprogram = false;
    assert(!VKBE_WarmSourceBatch(&batch, target, 0, false, false, false, false));
    p.stockvkprogram = true;
    clear();
    status = VK_ERROR_DEVICE_LOST;
    if (!setjmp(fatal))
    {
        VKBE_WarmSourceBatch(&batch, target, 0, true, false, false, false);
        assert(!"device loss must not be swallowed");
    }
    assert(!p.pipelines && binds == 1 && creates == 4);
    status = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    BE_BindPipeline(&p, s.flags, bits, perm, true);
    BE_BindPipeline(&p, s.flags, bits, perm, true);
    assert(p.pipelines && !p.pipelines->pipeline && !shaderstate.rc.activepipeline && creates == 5 && binds == 1);
    clear();
    // P2572: both face choices share the no-cull pipeline, including a reflected
    // view. The next ordinary draw must select its original pipeline again.
    {
        const unsigned int offset = SHADER_POLYGONOFFSET;
        const unsigned saved_creates = creates, saved_binds = binds;
        unsigned before;
        VkPipeline normal, both;
        status = VK_SUCCESS;
        scene.flipcull = 0;
        BE_BindPipeline(&p, s.flags | offset, bits, perm, false);
        normal = shaderstate.rc.activepipeline;
        before = creates;
        shaderstate.flags = BEF_FORCETWOSIDED | BEF_NOSHADOWS;
        BE_BindPipeline(&p, s.flags | offset, bits, perm, false);
        both = shaderstate.rc.activepipeline;
        assert(normal && both && both != normal && creates == before + 1);
        assert(BE_FindPipeline(&p, offset, bits, perm | target)->pipeline == both);
        scene.flipcull = SHADER_CULL_FLIP;
        BE_BindPipeline(&p, SHADER_CULL_BACK | offset, bits, perm, false);
        assert(shaderstate.rc.activepipeline == both && creates == before + 1);
        shaderstate.flags = 0;
        BE_BindPipeline(&p, offset, bits, perm, false);
        assert(shaderstate.rc.activepipeline == both && creates == before + 1);
        BE_BindPipeline(&p, SHADER_CULL_BACK | offset, bits, perm, false);
        assert(shaderstate.rc.activepipeline == normal && creates == before + 1);
        clear();
        creates = saved_creates; binds = saved_binds;
        shaderstate.rc.activepipeline = VK_NULL_HANDLE;
        puts("PASS: P2572 forced two-sided, flipped winding, offset and next normal draw");
    }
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
    // next warm-up; a lost device is fatal but must still release the detached queue.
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
    assert(creates == 28 && !p.pipelines && !vkwarm.job && !queue_allocations);
    assert(strstr(fatal_message, "vmt/lightmapped#ENVTINT=0.5 for material <map preparation>"));
    status = VK_SUCCESS;
    assert(VKBE_WarmSourceBatch(&batch, target, 0, false, false, false, false) == 1 && p.pipelines);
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
        {   // P2564: simple props fade unbaked too, both in the main view and in water.
            texnums_t simple = {0};
            texnums_t *saved = s.defaulttextures;
            char *oldname = p.name;
            s.defaulttextures = &simple;
            p.name = "vmt/vertexlit#COLOR=1,1,1";
            assert(VKBE_WarmSourceMaterial(&s, target, 0, false) == 4);
            assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, target));
            assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, target | PERMUTATION_VC | PERMUTATION_VERTEX_COLOUR_UNORM8));
            assert(VKBE_WarmSourceMaterial(&s, 0, SHADER_CULL_FLIP, false) == 4);
            assert(BE_FindPipeline(&p, SHADER_CULL_BACK, fade, 0));
            clear();
            // P2669: Canals fogged refraction and mirror, plain format,
            // forced blend. Never reuse the main FP16/MSAA or baked key.
            assert(VKBE_WarmSourceMaterial(&s, target, 0, true) == 4);
            assert(!BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, PERMUTATION_FOG));
            assert(VKBE_WarmSourceMaterial(&s, 0, 0, true) == 4);
            assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, PERMUTATION_FOG));
            assert(!BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, PERMUTATION_FOG | PERMUTATION_SOURCE_LINEAR_BLEND));
            assert(!VKBE_WarmSourceMaterial(&s, 0, 0, true));
            assert(VKBE_WarmSourceMaterial(&s, 0, SHADER_CULL_FLIP, true) == 4);
            assert(BE_FindPipeline(&p, SHADER_CULL_BACK, fade, PERMUTATION_FOG));
            clear();
            s.materialnofog = true;
            assert(VKBE_WarmSourceMaterial(&s, 0, 0, true) == 4);
            assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, 0));
            assert(!BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, PERMUTATION_FOG));
            s.materialnofog = false;
            clear();
            puts("PASS: P2669 unbaked prop fades in both water views, retaining fog and winding");
            p.name = "vmt/unlit#MASK=0.5#MASKLT";
            assert(VKBE_WarmSourceMaterial(&s, target, 0, false) == 2);
            assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, target | PERMUTATION_SOURCE_CUTOUT_COVERAGE));
            assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, target));
            assert(!BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, target | PERMUTATION_SOURCE_LINEAR_BLEND));
            clear();
            // P2637: fog stays on a faded cutout, but coverage and authored alpha do not.
            assert(VKBE_WarmSourceMaterial(&s, target, 0, true) == 2);
            assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits, target | PERMUTATION_FOG | PERMUTATION_SOURCE_CUTOUT_COVERAGE));
            assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, target | PERMUTATION_FOG));
            clear();
            s.materialnofog = true;
            assert(VKBE_WarmSourceMaterial(&s, target, 0, true) == 2);
            assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, fade, target));
            s.materialnofog = false;
            clear();
            p.sourcecutoutcoverage = false;
            p.name = "vmt/unlit";
            assert(VKBE_WarmSourceMaterial(&s, target, 0, false) == 1);
            clear();
            p.sourcecutoutcoverage = true;
            p.name = oldname;
            s.defaulttextures = saved;
            puts("PASS: P2564 clear unbaked prop and masked unlit fades, no forced coverage or linear blend");
        }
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
        assert(VKBE_WarmSourceBatch(&batch, target, 0, true, false, false, false) == 2);
        assert(!VKBE_WarmSourceBatch(&batch, target, 0, true, false, false, false));
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, brush, fogkey));
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, bits | SBITS_MISC_FULLRATE, fogkey | PERMUTATION_SOURCE_CUTOUT_COVERAGE));
        assert(!BE_FindPipeline(&p, SHADER_CULL_FRONT, brush, fogkey | PERMUTATION_SOURCE_LINEAR_BLEND));
        t.bump = NULL;
        assert(VKBE_WarmSourceBatch(&batch, target, 0, true, false, false, false) == 2);
        assert(BE_FindPipeline(&p, SHADER_CULL_FRONT, brush, target | PERMUTATION_FOG));
        clear();
        assert(VKBE_WarmSourceBatch(&batch, 0, SHADER_CULL_FLIP, true, false, true, false) == 1);
        assert(VKBE_WarmSourceBatch(&batch, target, 0, false, false, false, false) == 1);
        p.name = "vmt/lightmapped#ENVTINT=0.5";
        assert(VKBE_WarmSourceBatch(&batch, target, 0, true, false, false, false) == 1);
        assert(!BE_FindPipeline(&p, SHADER_CULL_FRONT, brush, target | PERMUTATION_FOG));
        puts("PASS: fogged brush fades, bumped and plain, no capture/clear/specialized fanout");
        clear();
        p.sourcelinearblend = p.sourcecutoutcoverage = false;
        p.name="vmt/refractanim#OPAQUE#SCROLL=1";
        s.passes[0].shaderbits=brush|SBITS_MISC_DEPTHWRITE;
        assert(VKBE_WarmSourceMaterial(&s,target,0,false)==1);
        assert(VKBE_WarmSourceMaterial(&s,0,0,false)==1);
        assert(BE_FindPipeline(&p,SHADER_CULL_FRONT,s.passes[0].shaderbits,target));
        assert(BE_FindPipeline(&p,SHADER_CULL_FRONT,s.passes[0].shaderbits,0));
        clear();
        p.name="vmt/refractanimx";
        assert(!VKBE_WarmSourceMaterial(&s,target,0,false));
        {
            // P2583: one registered material can draw on a wall and on a prop.
            // Only the flat batch drops its write; both still test against the scene.
            static model_t model;
            entity_t ent = {0};
            shader_t pane = s;
            batch_t b = {0};
            const unsigned int write = brush | SBITS_MISC_DEPTHWRITE;
            pane.remapto = b.shader = &pane;
            pane.flags |= SHADER_HASCURRENTRENDER;
            pane.sort = SHADER_SORT_NEAREST;
            pane.prog = NULL;
            pane.passes[0].prog = &p;
            pane.passes[0].texgen = T_GEN_CURRENTRENDER;
            pane.passes[0].numMergedPasses = pane.numpasses = 4;
            b.ent = &r_worldentity;
            shaderstate.mode = BEM_STANDARD;
            shaderstate.curshader = &pane;
            shaderstate.curbatch = &b;
            assert(VKBE_PaneBits(&p, write) == write);  // lookalike
            p.name = "vmt/refractanim#OPAQUE#SCROLL=1";
            assert(VKBE_WarmSourceMaterial(&pane,target,0,false)==2);
            assert(!VKBE_WarmSourceMaterial(&pane,target,0,false));
            assert(VKBE_WarmSourceMaterial(&pane,0,0,false)==2);
            assert(BE_FindPipeline(&p,SHADER_CULL_FRONT,write,target));
            assert(BE_FindPipeline(&p,SHADER_CULL_FRONT,brush,target));
            assert(BE_FindPipeline(&p,SHADER_CULL_FRONT,write,0));
            assert(BE_FindPipeline(&p,SHADER_CULL_FRONT,brush,0));
            assert(VKBE_PaneBits(&p, write) == brush);
            assert(pane.passes[0].shaderbits == write);
            p.name = "vmt/refract#OPAQUE";
            b.ent = &ent;
            assert(VKBE_PaneBits(&p, write) == brush);
            ent.model = &model;
            model.type = mod_brush;
            assert(VKBE_PaneBits(&p, write) == brush);
            model.type = mod_alias;
            assert(VKBE_PaneBits(&p, write) == write);
            b.ent = &r_worldentity;
            b.flags = BEF_UNDERBLEND;
            assert(VKBE_PaneBits(&p, write) == write);
            b.flags = BEF_VIEWMODEL;
            assert(VKBE_PaneBits(&p, write) == write);
            b.flags = 0;
            p.stockvkprogram = false;
            assert(VKBE_PaneBits(&p, write) == write);
            p.stockvkprogram = true;
            shaderstate.mode = BEM_DEPTHONLY;
            assert(VKBE_PaneBits(&p, write) == write);
            shaderstate.mode = BEM_STANDARD;
            shaderstate.shadowpass = true;
            assert(VKBE_PaneBits(&p, write) == write);
            shaderstate.shadowpass = false;
            shaderstate.dummybatch = b;
            shaderstate.curbatch = &shaderstate.dummybatch;
            assert(VKBE_PaneBits(&p, write) == write);
            shaderstate.curbatch = &b;
            pane.flags |= SHADER_HASREFLECT;
            assert(VKBE_PaneBits(&p, write) == write);
            pane.flags &= ~SHADER_HASREFLECT;
            pane.passes[0].numMergedPasses--;
            assert(VKBE_PaneBits(&p, write) == write);
            pane.passes[0].numMergedPasses++;
            pane.sort = SHADER_SORT_BLEND;
            assert(VKBE_PaneBits(&p, write) == write);
            pane.sort = SHADER_SORT_NEAREST;
            pane.passes[0].texgen = T_GEN_DIFFUSE;
            assert(VKBE_PaneBits(&p, write) == write);
            shaderstate.curbatch = NULL;
            shaderstate.curshader = NULL;
            clear();
            puts("PASS: flat refraction tests without writing; prop and capture keys retained");
        }
        {
            // P2580: detail skins can survive a level change or slot reuse.
            model_t cell = {0};
            galiasinfo_t mesh = {0};
            galiasskin_t skin = {0};
            skinframe_t frame = {0};
            shader_t grass = s;
            p.name = "vmt/detail#MAXD=1200#FADE=400#TEXOPACITY";
            grass.model = &cell;
            grass.remapto = &grass;
            grass.flags = 0;
            grass.passes[0].shaderbits = SBITS_MISC_FULLRATE | SBITS_MISC_DEPTHWRITE;
            strcpy(cell.publicname, "*detail/3");
            cell.type = mod_alias; cell.loadstate = MLS_LOADED;
            cell.meshinfo = &mesh; mesh.numskins = 1; mesh.ofsskins = &skin;
            skin.numframes = 1; skin.frame = &frame; frame.shader = &grass;
            cell.datasequence = cl.worldmodel->datasequence + 1;
            assert(!VKBE_WarmSourceMaterial(&grass,target,0,false));
            cell.datasequence = cl.worldmodel->datasequence;
            cell.loadstate = MLS_LOADING;
            assert(!VKBE_WarmSourceMaterial(&grass,target,0,false));
            cell.loadstate = MLS_LOADED;
            frame.shader = &s;
            assert(!VKBE_WarmSourceMaterial(&grass,target,0,false));
            frame.shader = &grass;
            assert(VKBE_WarmSourceMaterial(&grass,target,0,false)==1);
            assert(BE_FindPipeline(&p,0,0x410000,target));
            clear();
            puts("PASS: current detail cell warms its exact cutout; old maps, reused skins and unfinished cells excluded");
        }
        {
            // P2576: tags here are not interchangeable. Keep each registered
            // program's flags and the scene/capture formats from actual draws.
            shader_t particles = s;
            particles.remapto = &particles;
            particles.sort = SHADER_SORT_ADDITIVE;
            particles.flags = SHADER_POLYGONOFFSET;
            particles.passes[0].shaderbits = SBITS_MISC_FULLRATE | SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
            p.name = "ftesurf_motes#GAIN=1.8";
            assert(VKBE_WarmSourceMaterial(&particles,target,0,false)==1);
            assert(VKBE_WarmSourceMaterial(&particles,0,0,false)==1);
            assert(!VKBE_WarmSourceMaterial(&particles,0,0,false));
            assert(BE_FindPipeline(&p,0x40,0x400062,target) && BE_FindPipeline(&p,0x40,0x400062,0));
            clear();
            particles.flags = 0;
            p.name = "ftesurf_psnow";
            assert(VKBE_WarmSourceMaterial(&particles,target,0,false)==1);
            assert(BE_FindPipeline(&p,0,0x400062,target));
            clear();
            p.name = "ftesurf_psnow_extra";
            assert(!VKBE_WarmSourceMaterial(&particles,target,0,false));
            p.name = "vmt/lightmapped#ADDITIVE";
            particles.flags = SHADER_CULL_FRONT;
            particles.passes[0].shaderbits = SBITS_MISC_FULLRATE | SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ONE;
            assert(VKBE_WarmSourceMaterial(&particles,0,SHADER_CULL_FLIP,false)==1);
            assert(BE_FindPipeline(&p,SHADER_CULL_BACK,0x400022,0));
            clear();
            p.name = "vmt/emissive#ENVSRCMASK#ADDITIVE";
            p.supportedpermutations = PERMUTATION_FOG;
            assert(VKBE_WarmSourceMaterial(&particles,target,0,true)==1);
            assert(BE_FindPipeline(&p,SHADER_CULL_FRONT,0x400022,target|PERMUTATION_FOG));
            assert(!VKBE_WarmSourceMaterial(&particles,target,0,true));
            clear();
            p.name = "vmt/emissive_extra#ADDITIVE";
            assert(!VKBE_WarmSourceMaterial(&particles,target,0,true));
            particles.sort = SHADER_SORT_OPAQUE;
            p.name = "vmt/emissive";
            assert(!VKBE_WarmSourceMaterial(&particles,target,0,true));
            p.name = "vmt/lightmapped#ADDITIVE";
            assert(!VKBE_WarmSourceMaterial(&particles,0,0,false));
            puts("PASS: registered dust gain, map snow, fogged additive emissive and lightmapped captures; no opaque fanout");
        }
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
            // First flash, tile flecks and knife cuts: the main target, no fog key.
            flash = p;
            VKBE_WarmWeaponEffects(target, 0, false);
            VKBE_WarmWeaponEffects(target, 0, false);
            assert(vkwarm.count==14);
            assert(jobs[11].p==&flash && jobs[11].bits==0x400022 && jobs[11].flags==0);
            assert(jobs[12].p==&p && jobs[12].bits==0x400065 && jobs[12].flags==0);
            assert(jobs[13].p==&flat && jobs[13].bits==0x400093 && jobs[13].flags==0x48);
            assert(jobs[11].perm==target && jobs[12].perm==target && jobs[13].perm==target);
            // P2573: no extra fire work for empty, unrelated or expired maps.
            flame=p;
            VKBE_WarmFire(target,0,true,NULL);
            VKBE_WarmFire(target,0,true,"\"env_firesource\"");
            vkwarm.deadline=now;
            VKBE_WarmFire(target,0,true,"\"env_fire\"");
            assert(vkwarm.count==14);
            vkwarm.deadline=now+50;
            VKBE_WarmFire(target,0,false,"\"env_fire\"");
            VKBE_WarmFire(target,0,false,"\"env_fire\"");
            assert(vkwarm.count==17);
            assert(jobs[14].p==&flame && jobs[14].bits==0x400062 && jobs[14].flags==0x40);
            assert(jobs[15].p==&sprite && jobs[15].bits==0x400025 && jobs[15].flags==0x48);
            assert(jobs[16].p==&twice && jobs[16].bits==0x400065 && jobs[16].flags==0x48);
            assert(jobs[14].perm==target && jobs[15].perm==target && jobs[16].perm==target);
            flame.vert=NULL;
            puts("PASS: clear main-view fire and sprites, no fog variant, deduplicated and budgeted");
            // P2575: only the selected depth input; the output is never multisampled.
            blur=blurms=p;
            sh_config.texfmt[PTI_RGBA16F]=true;
            VKBE_WarmSpeedBlur(target); assert(vkwarm.count==17);
            r_speedblur.ival=1; vkwarm.deadline=now;
            VKBE_WarmSpeedBlur(target); assert(vkwarm.count==17);
            vkwarm.deadline=now+5;
            VKBE_WarmSpeedBlur(target); VKBE_WarmSpeedBlur(target); VKBE_WarmSpeedBlur(0);
            assert(vkwarm.count==19 && jobs[17].p==&blurms && jobs[18].p==&blur);
            r_taa.ival=1;
            VKBE_WarmSpeedBlur(0); assert(vkwarm.count==20 && jobs[19].p==&blur);
            for (int i=17;i<20;++i)
                assert(jobs[i].flags==8 && jobs[i].bits==0x420000 && jobs[i].perm==(i==18 ? 0 : PERMUTATION_BEM_FP16));
            r_taa.ival=r_speedblur.ival=0;
            puts("PASS: opt-in speed blur, matching depth input, single-sample LDR, HDR and TAA targets");
            // P2643: main-view decals, not covered by the single-sample water target.
            r_fog_progless.ival=0;
            VKBE_WarmWeaponEffects(target,0,true);
            assert(vkwarm.count==20);
            r_fog_progless.ival=1;
            VKBE_WarmWeaponEffects(target,0,true);
            VKBE_WarmWeaponEffects(target,0,true);
            assert(vkwarm.count==21 && jobs[20].p==&flat && jobs[20].bits==0x400093);
            assert(jobs[20].perm==(target|PERMUTATION_FOG) && jobs[20].flags==0x48);
            // P2648: CSQC may not register the sun material until well into the run.
            sunglow=p;
            vkwarm.deadline=now+10;
            VKBE_WarmSunGlow(target,0,true,0,true,NULL);
            VKBE_WarmSunGlow(target,0,true,0,true,"\"env_sun_other\"");
            assert(vkwarm.count==21);
            VKBE_WarmSunGlow(target,0,true,0,true,"\"env_sun\"");
            VKBE_WarmSunGlow(target,0,true,0,true,"\"env_sun\"");
            assert(vkwarm.count==24);
            assert(jobs[21].p==&sunglow && jobs[21].bits==0x400025 && jobs[21].flags==8 && jobs[21].perm==target);
            assert(jobs[22].p==&sunglow && jobs[22].bits==0x400025 && jobs[22].flags==8 && !jobs[22].perm);
            assert(jobs[23].p==&sunglow && jobs[23].bits==0x400025 && jobs[23].flags==16 && !jobs[23].perm);
            cvar_t no_depth={0}; sun_depth=&no_depth;
            VKBE_WarmSunGlow(target,SHADER_CULL_FLIP,false,0,false,"\"env_sun\"");
            assert(vkwarm.count==26 && jobs[24].bits==0x420025 && jobs[24].flags==16);
            sun_depth=NULL; sunglow.vert=NULL;
            flame.vert=p.vert;
            VKBE_WarmFire(target,0,true,"\"env_fire\"");
            flame.vert=NULL;
            assert(vkwarm.count==31 && jobs[26].p==&flame && !jobs[26].perm && jobs[26].bits==0x400062);
            assert(jobs[27].p==&sprite && jobs[27].flags==0x48 && !jobs[27].perm);
            assert(jobs[29].p==&sprite && jobs[29].flags==0x50 && !jobs[29].perm);
            // Subsequent brush-only map tests count every compile; leave no weapon programs loaded.
            flash.vert = NULL;
            shaderstate.programfixedemu[0] = shaderstate.programfixedemu[1] = NULL;
            vkwarm.job=NULL;vkwarm.count=0;
        }
        puts("PASS: non-VC fade, deadline, scan limit, two-texture, stock emitter and fixed capture keys");
        batch.next = NULL;
        r_reflectmultisample.ival = 0;
        clear();
    }
    {   // FTESurf Patch 2479: programs, cvars, brush entities, the main view's sky.
        assert(VKBE_WarmBatchProgram("vmt/animated#MASK=0.5", false) && VKBE_WarmBatchProgram("vmt/unlitreflect#BASE", true));
        assert(VKBE_WarmBatchProgram("vmt/lmreflect", true) && VKBE_WarmBatchProgram("vmt/water#DEPTH", false));
        assert(!VKBE_WarmBatchProgram("vmt/water#DEPTH", true) && !VKBE_WarmBatchProgram("vmt/vertexlit", false));
        assert(!VKBE_WarmBatchProgram("vmt/animatedx", false) && !VKBE_WarmBatchProgram("vmt/lightmapped_propsun", false));
        assert(VKBE_WarmBatchProgram("vmt/imposter#NOFOG", true) && VKBE_WarmBatchProgram("vmt/emissive", false));
        assert(VKBE_WarmBatchProgram("vmt/waterbudget#X", false) && !VKBE_WarmBatchProgram("vmt/waterbudget#X", true));
        assert(VKBE_WarmBatchProgram("vmt/watersheet", false) && !VKBE_WarmBatchProgram("vmt/watersheet", true));
        {   // Specialisation cvars in BE_CreatePipeline's order: blob constants skipped, a missing cvar kept as NULL.
            static unsigned char blob[1024];
            static const struct { unsigned id; char type; int size; const char *name; } e[] = {
                {16, 'B', 1, "linearblend"}, {17, 'f', 1, "test_cva"}, {18, 'i', 1, "nosuch"}, {19, 'v', 3, "test_cvb"}};
            program_t cp = {0};
            cvar_t *out[VK_WARM_CVARS];
            size_t n = 0;
            unsigned int i;
            for (i = 0; i < 4 + VK_WARM_CVARS; i++)
            {
                unsigned id = i < 4 ? e[i].id : 40 + i;
                const char *name = i < 4 ? e[i].name : "test_cva";
                int size = i < 4 ? e[i].size : 1;
                blob[n] = id >> 8; blob[n+1] = id; blob[n+2] = i < 4 ? e[i].type : 'f'; blob[n+3] = '0' + size;
                strcpy((char *)blob + n + 4, name);
                n += 4 + strlen(name) + 1;
                memset(blob + n, 0, 4 * size);
                n += 4 * size;
                if (i == 3)
                {
                    cp.cvardata = blob;
                    cp.cvardatasize = n;
                    memset(out, 0xff, sizeof(out));
                    assert(VKBE_WarmResolveCvars(&cp, out));
                    assert(out[0] == &test_cva && out[1] == NULL && out[2] == &test_cvb);
                }
            }
            cp.cvardatasize = n;  // 3 + 16 lookups: more than a job holds, so not queued
            assert(!VKBE_WarmResolveCvars(&cp, out));
            cp.cvardata = NULL; cp.cvardatasize = 0;
            assert(VKBE_WarmResolveCvars(&cp, out));
        }
        {   // P2564: a linked portal's face keeps the main target, its sky mask draws into the plain view.
            shader_t ps = {0}, *list[] = {&ps};
            program_t face = p;
            struct vk_warmjob jobs[VK_WARM_JOBS] = {{0}};
            unsigned int scanned = 0;
            face.name = "ftesurf_portal"; face.pipelines = NULL; face.refs = 3;
            face.sourcecutoutcoverage = face.sourcelinearblend = false;
            ps.uses = ps.numpasses = 1; ps.remapto = &ps;
            ps.passes[0].prog = &face; ps.passes[0].shaderbits = bits;
            depthprog = face; depthprog.name = "depthonly";
            r_shaders = list; r_numshaders = 1; r_halfrate.ival = 0;
            vkwarm.count = 0; vkwarm.job = jobs; vkwarm.deadline = now + 100;
            memset(vkwarm_hash, 0, sizeof(vkwarm_hash));
            VKBE_WarmVisibleMaterials(target,0,false,false,0,false,&scanned);
            qboolean foundface = false, foundmask = false;
            for (unsigned int i = 0; i < vkwarm.count; ++i) {
                if (jobs[i].p == &face && jobs[i].perm == target && jobs[i].bits == bits) foundface = true;
                if (jobs[i].p == &depthprog && !jobs[i].perm && jobs[i].bits == (SBITS_MISC_FULLRATE|SBITS_MISC_DEPTHWRITE|SBITS_MASK_BITS)) foundmask = true;
            }
            assert(foundface && foundmask);
            depthprog.vert = NULL; r_numshaders = 0; r_shaders = NULL;
            vkwarm.count = 0; vkwarm.job = NULL;
            puts("PASS: P2564 linked portal face and single-sample depth mask");
        }
        {   // A brush entity's own batch (surf_tendies' *12/*70/*72/*162): ordinary and sun keys; a fade or additive
            // blend from its baseline or the packet just read; the plain shared program faded regardless.
            static model_t sub;
            static shader_t bs;
            static program_t bp;
            batch_t bb = {0};
            entity_state_t base[3] = {{0}};
            packet_entities_t pk = {0};
            unsigned int before;
            int looks = sunlookups;
            const unsigned int bfade = SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
            const unsigned int badd = SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE;
            bp = p; bp.pipelines = NULL; bp.name = "vmt/lightmapped#SCROLL=1"; bp.supportedpermutations = 0;
            bp.sourcecutoutcoverage = bp.sourcelinearblend = false;
            sunvariant = bp; // same texture and coverage permutations as the base program
            bs = s; bs.remapto = bb.shader = &bs; bs.passes[0].prog = &bp; bs.prog = NULL; bs.flags = SHADER_CULL_FRONT;
            bs.passes[0].shaderbits = SBITS_MISC_DEPTHWRITE; bs.materialnofog = true;
            sub.submodelof = &world; sub.loadstate = MLS_LOADED; sub.batches[SHADER_SORT_OPAQUE] = &bb;
            memset(world.batches, 0, sizeof(world.batches));
            cl.model_precache[2] = &sub;
            cl.fog[FOGTYPE_AIR].density = 0;
            r_numshaders = 0;
            sky.vert = depthprog.vert = NULL;
            sun_expected = true;
            vk_source_world_warm.ival = 1;
            vk_source_world_warm_threads.ival = 0;
            r_mapready_predict.value = 10;
            before = creates;
            VKBE_SourceWorldMapActive();
            assert(creates == before + 2 && sunlookups == looks + 1);
            assert(BE_FindPipeline(&bp, SHADER_CULL_FRONT, SBITS_MISC_DEPTHWRITE, target) && !bp.pipelines->next);
            assert(BE_FindPipeline(&sunvariant, SHADER_CULL_FRONT, SBITS_MISC_DEPTHWRITE, target));
            assert(!strcmp(sunname, "vmt/lightmapped_propsun#SCROLL=1") && !bb.ent);
            free(bp.pipelines); bp.pipelines = NULL;
            free(sunvariant.pipelines); sunvariant.pipelines = NULL;
            entity_t ent = {0}; ent.model = &sub; sub.type = mod_brush; bb.ent = &ent;
            bb.flags = BEF_NOSHADOWS; // casts nothing, can still receive
            assert(VKBE_SourceSunOpaque(&bb, &bs, &bp, bits));
            assert(!VKBE_SourceSunOpaque(&bb, &bs, &bp, bfade));
            bs.flags |= SHADER_HASREFRACT;
            assert(!VKBE_SourceSunOpaque(&bb, &bs, &bp, bits));
            bs.flags &= ~SHADER_HASREFRACT;
            ent.flags = RF_TRANSLUCENT;
            assert(!VKBE_SourceSunOpaque(&bb, &bs, &bp, bits));
            ent.flags = 0; sub.submodelof = NULL;
            assert(!VKBE_SourceSunOpaque(&bb, &bs, &bp, bits));
            sub.submodelof = &world; bb.flags = 0; bb.ent = NULL;
            sun_expected = false; looks = sunlookups;
            puts("PASS: P2568 inline opaque sun receiver and warm key, not faded, refractive or standalone brushes");
            // P2564: before any packet, a client-only func_lod can fade a specialized brush.
            world.entities_raw = "{\"classname\" \"func_lod\" \"model\" \"*2\"}";
            before = creates;
            VKBE_SourceWorldMapActive();
            assert(creates == before + 2 && BE_FindPipeline(&bp, SHADER_CULL_FRONT, bfade, target));
            assert(!BE_FindPipeline(&bp, SHADER_CULL_FRONT, bfade, 0)); // dry map
            while (bp.pipelines) { struct pipeline_s *nx = bp.pipelines->next; free(bp.pipelines); bp.pipelines = nx; }
            world.entities_raw = NULL;
            puts("PASS: P2564 client-only LOD brush fade without a baseline");
            base[1].modelindex = 2; base[1].trans = 100;
            base[2].modelindex = 2; base[2].trans = 255; base[2].effects = NQEF_ADDITIVE;
            base[0].modelindex = MAX_PRECACHE_MODELS; base[0].trans = 1;  // out of range: ignored
            cl_baselines = base; cl_baselines_count = 3;
            before = creates;
            VKBE_SourceWorldMapActive();
            assert(creates == before + 3);
            assert(BE_FindPipeline(&bp, SHADER_CULL_FRONT, bfade, target));
            assert(!BE_FindPipeline(&bp, SHADER_CULL_FRONT, bfade, target | PERMUTATION_SOURCE_LINEAR_BLEND));
            assert(BE_FindPipeline(&bp, SHADER_CULL_FRONT, badd, target));
            while (bp.pipelines) { struct pipeline_s *nx = bp.pipelines->next; free(bp.pipelines); bp.pipelines = nx; }
            cl_baselines_count = 0;
            pk.num_entities = 1; pk.entities = &base[1];
            cl.currentpackentities = &pk;
            before = creates;
            VKBE_SourceWorldMapActive();
            assert(creates == before + 2 && BE_FindPipeline(&bp, SHADER_CULL_FRONT, bfade, target));
            while (bp.pipelines) { struct pipeline_s *nx = bp.pipelines->next; free(bp.pipelines); bp.pipelines = nx; }
            cl.currentpackentities = NULL;
            bp.name = "vmt/lightmapped";
            before = creates;
            VKBE_SourceWorldMapActive();
            assert(creates == before + 2 && BE_FindPipeline(&bp, SHADER_CULL_FRONT, bfade, target) && sunlookups == looks);
            while (bp.pipelines) { struct pipeline_s *nx = bp.pipelines->next; free(bp.pipelines); bp.pipelines = nx; }
            // An authored blend keeps its own bits under a fade; only another world's or an unloaded model is skipped.
            bs.passes[0].shaderbits = bfade;
            bp.name = "vmt/lightmapped#SCROLL=1";
            cl_baselines_count = 3;
            before = creates;
            VKBE_SourceWorldMapActive();
            assert(creates == before + 2 && BE_FindPipeline(&bp, SHADER_CULL_FRONT, bfade, target) && BE_FindPipeline(&bp, SHADER_CULL_FRONT, badd, target));
            while (bp.pipelines) { struct pipeline_s *nx = bp.pipelines->next; free(bp.pipelines); bp.pipelines = nx; }
            sub.loadstate = MLS_LOADING;
            before = creates;
            VKBE_SourceWorldMapActive();
            sub.loadstate = MLS_LOADED;
            sub.submodelof = &sub;
            VKBE_SourceWorldMapActive();
            assert(creates == before && !bp.pipelines);
            cl.model_precache[2] = NULL; cl_baselines = NULL; cl_baselines_count = 0;
            sun_expected = false;
        }
        {   // A fogged spawn with the player's vbsp_fog 0 is played clear (surf_olivia): the loaded props get clear keys,
            // the world keeps its fog key as an alternate. With fog on, the props get the fog key as before.
            static shader_t ps, bs;
            static program_t pp, bp;
            batch_t bb = {0};
            shader_t *one[] = {&ps};
            unsigned int before;
            const unsigned int vbits = SBITS_MISC_DEPTHWRITE;
            const unsigned int fade = SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
            pp = p; pp.pipelines = NULL; pp.name = "vmt/vertexlit"; pp.supportedpermutations = PERMUTATION_FOG;
            pp.sourcecutoutcoverage = pp.sourcelinearblend = false;
            ps = s; ps.remapto = &ps; ps.prog = NULL; ps.passes[0].prog = &pp; ps.uses = 2; ps.flags = SHADER_CULL_FRONT;
            ps.passes[0].shaderbits = vbits; ps.materialnofog = false; ps.defaulttextures = &t;
            texnums_t saved = t;
            program_t *emu0 = shaderstate.programfixedemu[0], *emu1 = shaderstate.programfixedemu[1];
            int progless = r_fog_progless.ival;
            void *sv = sprite.vert, *tv = twice.vert, *mv = motes.vert;
            shaderstate.programfixedemu[0] = shaderstate.programfixedemu[1] = NULL;  // only this case's keys
            r_fog_progless.ival = 0;
            sprite.vert = twice.vert = motes.vert = NULL;
            t.bump = t.reflectcube = t.fullbright = NULL;
            r_shaders = one; r_numshaders = 1;
            bp = pp; bp.name = "vmt/lightmapped";
            bs = ps; bs.remapto = bb.shader = &bs; bs.passes[0].prog = &bp; bs.uses = 1;
            memset(world.batches, 0, sizeof(world.batches));
            world.batches[SHADER_SORT_OPAQUE] = &bb;
            bb.ent = &r_worldentity;
            cl.fog[FOGTYPE_AIR].density = 0.5f;
            sun_expected = false;
            vk_source_world_warm.ival = 1;
            r_mapready_predict.value = 10;
            mapfog_registered = 1; mapfog.value = 0;
            before = creates;
            VKBE_SourceWorldMapActive();
            assert(BE_FindPipeline(&pp, SHADER_CULL_FRONT, vbits, target) && !BE_FindPipeline(&pp, SHADER_CULL_FRONT, vbits, target | PERMUTATION_FOG));
            assert(BE_FindPipeline(&bp, SHADER_CULL_FRONT, SBITS_MISC_DEPTHWRITE, target));
            assert(BE_FindPipeline(&bp, SHADER_CULL_FRONT, SBITS_MISC_DEPTHWRITE, target | PERMUTATION_FOG));
            assert(bp.pipelines->permu == target);  // the clear key first
            // the fogged alternate also brings the existing fogged brush fade of the plain shared world material
            assert(BE_FindPipeline(&bp, SHADER_CULL_FRONT, SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA, target | PERMUTATION_FOG));
            assert(BE_FindPipeline(&pp, SHADER_CULL_FRONT, fade, target));
            assert(!BE_FindPipeline(&pp, SHADER_CULL_FRONT, fade, target | PERMUTATION_FOG));
            assert(creates == before + 5);
            while (bp.pipelines) { struct pipeline_s *nx = bp.pipelines->next; free(bp.pipelines); bp.pipelines = nx; }
            while (pp.pipelines) { struct pipeline_s *nx = pp.pipelines->next; free(pp.pipelines); pp.pipelines = nx; }
            mapfog.value = 1;
            VKBE_SourceWorldMapActive();
            assert(BE_FindPipeline(&pp, SHADER_CULL_FRONT, vbits, target | PERMUTATION_FOG) && !BE_FindPipeline(&pp, SHADER_CULL_FRONT, vbits, target));
            while (bp.pipelines) { struct pipeline_s *nx = bp.pipelines->next; free(bp.pipelines); bp.pipelines = nx; }
            while (pp.pipelines) { struct pipeline_s *nx = pp.pipelines->next; free(pp.pipelines); pp.pipelines = nx; }
            mapfog_registered = 0;
            cl.fog[FOGTYPE_AIR].density = 0;
            r_numshaders = 0;
            memset(world.batches, 0, sizeof(world.batches));
            t = saved;
            shaderstate.programfixedemu[0] = emu0; shaderstate.programfixedemu[1] = emu1;
            r_fog_progless.ival = progless;
            sprite.vert = sv; twice.vert = tv; motes.vert = mv;
        }
        {   // Light glows: an additive unlit material also gets the forced additive key; other blends do not.
            // A progless batch draws each pass with the stand-in program (flat for a constant pass colour).
            static shader_t gs;
            static program_t gp, emu, emuflat;
            batch_t gb = {0};
            program_t *e0 = shaderstate.programfixedemu[0], *e1 = shaderstate.programfixedemu[1];
            unsigned int before = creates;
            const unsigned int add = SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE;
            gp = p; gp.pipelines = NULL; gp.name = "vmt/unlit#ADDITIVE#VERTEXCOL#VERTEXALPHA"; gp.supportedpermutations = 0;
            gp.sourcecutoutcoverage = gp.sourcelinearblend = false;
            gs = s; gs.remapto = gb.shader = &gs; gs.prog = NULL; gs.passes[0].prog = &gp; gs.uses = 1; gs.flags = SHADER_CULL_FRONT;
            gs.materialnofog = true; gs.numpasses = 1;
            gs.passes[0].shaderbits = SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ONE;
            assert(VKBE_WarmSourceMaterial(&gs, target, 0, false) == 3);
            assert(BE_FindPipeline(&gp, SHADER_CULL_FRONT, SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ONE, target));
            assert(BE_FindPipeline(&gp, SHADER_CULL_FRONT, add, target));
            assert(BE_FindPipeline(&gp, SHADER_CULL_FRONT, add | SBITS_MISC_NODEPTHTEST, target));
            while (gp.pipelines) { struct pipeline_s *nx = gp.pipelines->next; free(gp.pipelines); gp.pipelines = nx; }
            gs.passes[0].shaderbits = SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
            assert(VKBE_WarmSourceMaterial(&gs, target, 0, false) == 1);
            while (gp.pipelines) { struct pipeline_s *nx = gp.pipelines->next; free(gp.pipelines); gp.pipelines = nx; }
            emu = emuflat = p; emu.pipelines = emuflat.pipelines = NULL;
            shaderstate.programfixedemu[0] = &emu; shaderstate.programfixedemu[1] = &emuflat;
            gs.passes[0].prog = NULL; gs.numpasses = 2;
            gs.passes[0].shaderbits = SBITS_MISC_FULLRATE | SBITS_SRCBLEND_DST_COLOR | SBITS_DSTBLEND_SRC_COLOR;
            gs.passes[0].flags = SHADER_PASS_NOCOLORARRAY;
            gs.passes[1] = gs.passes[0]; gs.passes[1].flags = 0; gs.passes[1].shaderbits = SBITS_MISC_FULLRATE | add;
            gs.materialnofog = false;
            assert(VKBE_WarmProglessBatch(&gb, target, 0, true) == 2);
            assert(BE_FindPipeline(&emuflat, SHADER_CULL_FRONT, gs.passes[0].shaderbits, target | PERMUTATION_FOG) && !emuflat.pipelines->next);
            assert(BE_FindPipeline(&emu, SHADER_CULL_FRONT, gs.passes[1].shaderbits, target | PERMUTATION_FOG) && !emu.pipelines->next);
            // P2648: line materials match the actual device capability and view winding.
            gs.wireframe=true; gs.numpasses=1; gs.passes[0]=gs.passes[1];
            gs.passes[0].shaderbits=SBITS_MISC_FULLRATE|SBITS_MISC_DEPTHWRITE|SBITS_SRCBLEND_ONE|SBITS_DSTBLEND_ZERO;
            vk.fillmodenonsolid=true;
            assert(VKBE_WarmProglessBatch(&gb,0,SHADER_CULL_FLIP,false)==1);
            assert(BE_FindPipeline(&emu,SHADER_CULL_BACK,0x410012,PERMUTATION_MATERIAL_LINES));
            vk.fillmodenonsolid=false;
            assert(VKBE_WarmProglessBatch(&gb,target,0,false)==1);
            assert(BE_FindPipeline(&emu,SHADER_CULL_FRONT,0x410012,target));
            gs.wireframe=false;
            gs.prog = &gp;  // a shader program: not progless
            assert(!VKBE_WarmProglessBatch(&gb, target, 0, true));
            while (emu.pipelines) { struct pipeline_s *nx = emu.pipelines->next; free(emu.pipelines); emu.pipelines = nx; }
            free(emuflat.pipelines);
            shaderstate.programfixedemu[0] = e0; shaderstate.programfixedemu[1] = e1;
            assert(creates == before + 8);
        }
        {   // P2637: scene lines in a reflected view use fill_trans, not every defaultfill.
            const unsigned int linebits = SBITS_MASK_ALPHA | SBITS_MISC_FULLRATE |
                SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
            program_t fill = p;
            shader_t lines = s;
            lines.remapto = &lines; lines.uses = lines.numpasses = 1;
            lines.prog = &fill; lines.flags = SHADER_CULL_FRONT;
            lines.passes[0].shaderbits = linebits;
            fill.name = "defaultfill"; fill.pipelines = NULL;
            fill.sourcelinearblend = fill.sourcecutoutcoverage = false;
            assert(!VKBE_WarmSourceMaterial(&lines, 0, SHADER_CULL_FLIP, true));
            shader_draw_fill_trans = &lines;
            assert(VKBE_WarmSourceMaterial(&lines, 0, SHADER_CULL_FLIP, true) == 1);
            assert(BE_FindPipeline(&fill, SHADER_CULL_BACK, linebits | SBITS_LINES, 0));
            shader_draw_fill_trans = NULL;
            free(fill.pipelines);
        }
        {   // The main view's sky faces and the sky's depth mask, not only the captures'.
            unsigned int scanned = 0, before = creates;
            const unsigned int full = SBITS_MISC_FULLRATE;
            sky = depthprog = p;
            sky.pipelines = depthprog.pipelines = NULL;
            r_numshaders = 0;
            r_halfrate.ival = 0;
            VKBE_WarmVisibleMaterials(target, 0, false, false, 0, false, &scanned);
            assert(creates == before + 2 && BE_FindPipeline(&sky, 0, full, target));
            assert(BE_FindPipeline(&depthprog, SHADER_CULL_FRONT, full | SBITS_MISC_DEPTHWRITE | SBITS_MASK_BITS, target));
            free(sky.pipelines); free(depthprog.pipelines);
            sky.pipelines = depthprog.pipelines = NULL;
            sky.vert = depthprog.vert = NULL;
        }
        {   // The queue's duplicate check (a hash over the key): every distinct key once, up to the cap, and a stale
            // table from the last queue neither drops a new key nor admits a duplicate.
            static struct vk_warmjob jobs[VK_WARM_JOBS];
            static program_t hp[3];
            unsigned int i, n = 0, round, c0 = creates;
            for (i = 0; i < 3; i++) { hp[i] = p; hp[i].pipelines = NULL; hp[i].supportedpermutations = ~0u; hp[i].sourcecutoutcoverage = false; hp[i].cvardata = NULL; hp[i].cvardatasize = 0; }
            for (round = 0; round < 2; round++)
            {
                vkwarm.job = jobs; vkwarm.count = 0;
                for (i = 0; i < VK_WARM_JOBS + 40; i++)
                {   // distinct keys: program, cull, blend bits and permutation all vary
                    program_t *kp = &hp[i % 3];
                    unsigned int fl = (i & 1) ? SHADER_CULL_FRONT : SHADER_CULL_BACK, bi = SBITS_MISC_DEPTHWRITE | ((i >> 1) & 7) << 12, pe = (i >> 4) & 0x7ff;
                    int r = VKBE_WarmSourcePipeline(kp, fl, bi, pe, target, false);
                    assert(r == (i < VK_WARM_JOBS));
                    assert(!VKBE_WarmSourcePipeline(kp, fl, bi, pe, target, false));  // a repeat is never queued
                    n += r;
                }
                assert(vkwarm.count == VK_WARM_JOBS);
                for (i = 0; i < vkwarm.count; i++)
                    assert(jobs[i].state == VKWARM_PENDING && !jobs[i].p->pipelines);
            }
            assert(n == 2 * VK_WARM_JOBS && creates == c0);  // queued only: nothing compiled
            vkwarm.job = NULL; vkwarm.count = 0;
        }
        puts("PASS: P2479 brush entity batches and fades, added programs, ordered cvars, main-view sky");
    }
    {   // FTESurf Patch 2479: the queue carries on after the loading card. Helpers are held (deferred) to stand in for
        // ones still compiling when the main thread's deadline passes.
        unsigned int before, bymain, k, i, merges, destroys, n;
        world.batches[SHADER_SORT_OPAQUE] = &batch;
        batch.next = NULL;
        sprite.vert = twice.vert = motes.vert = NULL;  // the four world keys only
        shaderstate.programfixedemu[0] = shaderstate.programfixedemu[1] = NULL;
        r_fog_progless.ival = 0;
        s.remapto = batch.shader = &s; s.prog = NULL; s.passes[0].prog = &p; s.flags = SHADER_CULL_FRONT;
        s.passes[0].shaderbits = SBITS_MISC_DEPTHWRITE; s.materialnofog = false; s.sort = SHADER_SORT_OPAQUE;
        p.name = "vmt/lightmapped#ENVTINT=0.5";
        p.supportedpermutations = PERMUTATION_FOG | PERMUTATION_BUMPMAP;
        sunvariant = p;
        sunvariant.pipelines = NULL;
        batch.ent = &r_worldentity;
        r_numshaders = 0;
        cl.fog[FOGTYPE_AIR].density = 0.5f;
        sun_expected = true;
        vk_source_world_warm.ival = 1;
        vk_source_world_warm_threads.ival = 4;
        vk_source_world_warm_late.ival = 1;
        defer_threads = 1;
        vk.pipelinecache = (VkPipelineCache)(uintptr_t)999;
        r_mapready_predict.value = 3;  // the fake clock: queueing, then two of the four keys before the deadline
        before = creates; merges = cache_merges; destroys = cache_destroys; joins = 0;
        VKBE_SourceWorldMapActive();
        bymain = creates - before;
        printf("background: %u queued, %u by the main thread\n", vkwarm.count, bymain);
        assert(vkwarm.background && vkwarm.job && vkwarm.count == 4 && nhelpers == 3 && !joins && !lockheld);
        assert(bymain == 2 && vkwarm.alive == 3 && cache_merges == merges);
        for (i = n = 0; i < vkwarm.count; i++)
            n += vkwarm.job[i].state == VKWARM_DONE;
        assert(n == bymain);  // linked before the card went
        // A draw needs a key no helper started: it takes it (the caller compiles it, as before); no helper does.
        for (k = 0; k < vkwarm.count && vkwarm.job[k].state != VKWARM_PENDING; k++)
            ;
        assert(k < vkwarm.count);
        {
            struct vk_warmjob tk = vkwarm.job[k];
            assert(!VKBE_WarmTake(tk.p, tk.flags, tk.bits, tk.perm) && vkwarm.job[k].state == VKWARM_DONE && vkwarm.bgtaken == 1);
            assert(creates == before + bymain && !BE_FindPipeline(tk.p, tk.flags, tk.bits, tk.perm));
        }
        // A helper carries on past the deadline: everything else, after the loading card.
        helper_run(&helpers[0]);
        assert(creates == before + 3 && !lockheld);
        for (i = n = 0; i < vkwarm.count; i++)
            if (vkwarm.job[i].state == VKWARM_BUILT)
            {
                assert(vkwarm.job[i].late);
                n++;
            }
        assert(n == 3 - bymain);
        // A draw links a built key at once; the frame's poll links the rest, and keeps the queue while helpers live.
        for (k = 0; k < vkwarm.count && vkwarm.job[k].state != VKWARM_BUILT; k++)
            ;
        assert(k < vkwarm.count);
        {
            struct vk_warmjob bk = vkwarm.job[k];
            struct pipeline_s *got = VKBE_WarmTake(bk.p, bk.flags, bk.bits, bk.perm);
            assert(got && got == BE_FindPipeline(bk.p, bk.flags, bk.bits, bk.perm) && got->pipeline == bk.handle);
        }
        VKBE_WarmPoll();
        assert(vkwarm.background && vkwarm.alive == 2);
        for (i = 0; i < vkwarm.count; i++)
            assert(vkwarm.job[i].state == VKWARM_DONE);
        helper_run(&helpers[1]);
        helper_run(&helpers[2]);
        assert(creates == before + 3 && vkwarm.alive == 0);
        VKBE_WarmPoll();  // all returned: joined, queue freed; the caches wait for the next loading card
        assert(!vkwarm.background && !vkwarm.job && joins == 3 && cache_merges == merges && !lockheld);
        for (n = 0, i = 0; i < 2; i++)
        {
            struct pipeline_s *pl;
            for (pl = i ? sunvariant.pipelines : p.pipelines; pl; pl = pl->next)
                n++;
        }
        assert(n == 3);  // each key built once; the taken one is the draw's to compile
        VKBE_WarmFinish(true);
        assert(cache_merges == merges + 3 && cache_destroys == destroys + 3);
        VKBE_WarmFinish(true);
        assert(cache_merges == merges + 3);
        while (sunvariant.pipelines) { struct pipeline_s *nx = sunvariant.pipelines->next; free(sunvariant.pipelines); sunvariant.pipelines = nx; }
        clear();
        // A program deleted mid-way (shaders are released and replaced in ordinary play): only its own keys go.
        // Its built key is linked to it (the deferred delete destroys it), its unstarted one is dropped; the
        // other program's keys keep compiling.
        before = creates; joins = 0;
        VKBE_SourceWorldMapActive();
        bymain = creates - before;
        assert(vkwarm.background && bymain == 2);
        {
            unsigned int mine = 0, theirs = 0, built = 0;
            for (i = 0; i < vkwarm.count; i++)
                if (vkwarm.job[i].state == VKWARM_PENDING)
                    (vkwarm.job[i].p == &sunvariant ? &mine : &theirs)[0]++;
            assert(mine && !theirs);  // the main thread took the plain keys; both sun keys wait
            VKBE_WarmForget(&p);      // nothing of p's is queued any more: no change
            assert(vkwarm.background && creates == before + 2);
            VKBE_WarmForget(&sunvariant);
            for (i = 0; i < vkwarm.count; i++)
            {
                assert(vkwarm.job[i].state == VKWARM_DONE);
                built += vkwarm.job[i].p == &sunvariant && vkwarm.job[i].handle;
            }
            assert(!built && vkwarm.background && !lockheld);
            helper_run(&helpers[0]);  // nothing left for it
            assert(creates == before + 2);
        }
        helper_run(&helpers[1]); helper_run(&helpers[2]);
        VKBE_WarmPoll();
        assert(!vkwarm.background && !vkwarm.job && !sunvariant.pipelines);
        VKBE_WarmFinish(true);
        clear();
        // A shader reload or new passes mid-way: the finish stops the helpers before their next key and links what
        // they built; nothing is compiled after it, and the next card merges their caches.
        before = creates; merges = cache_merges; joins = 0;
        VKBE_SourceWorldMapActive();
        bymain = creates - before;
        assert(vkwarm.background && bymain < 4);
        VKBE_WarmFinish(false);
        assert(!vkwarm.background && !vkwarm.job && joins == 3 && creates == before + bymain && cache_merges == merges);
        VKBE_SourceWorldMapActive();  // the next map's card merges the last one's caches first
        assert(cache_merges >= merges + 3);
        VKBE_WarmFinish(true);
        while (sunvariant.pipelines) { struct pipeline_s *nx = sunvariant.pipelines->next; free(sunvariant.pipelines); sunvariant.pipelines = nx; }
        clear();
        // Nothing left at the deadline: joined at the card as before, no background.
        r_mapready_predict.value = 10;
        before = creates; joins = 0;
        VKBE_SourceWorldMapActive();
        assert(!vkwarm.background && !vkwarm.job && joins == 3 && creates == before + 4);
        while (sunvariant.pipelines) { struct pipeline_s *nx = sunvariant.pipelines->next; free(sunvariant.pipelines); sunvariant.pipelines = nx; }
        clear();
        r_mapready_predict.value = 3;
        // Switched off: helpers stop at the deadline as before, and nothing outlives the card.
        vk_source_world_warm_late.ival = 0;
        before = creates; joins = 0;
        VKBE_SourceWorldMapActive();
        assert(!vkwarm.background && !vkwarm.job && joins == 3 && creates - before < 4);
        while (sunvariant.pipelines) { struct pipeline_s *nx = sunvariant.pipelines->next; free(sunvariant.pipelines); sunvariant.pipelines = nx; }
        clear();
        defer_threads = 0;
        vk_source_world_warm_threads.ival = 0;
        cl.fog[FOGTYPE_AIR].density = 0;
        sun_expected = false;
        puts("PASS: P2479 helpers carry on after the card, draws take or link queued keys, each key built once, caches merged behind a card");
    }

    {   // P2487: a material a skeletal model draws with GPU bones gets its SKELETAL keys queued after each plain one
        struct vk_warmjob jobs[VK_WARM_JOBS] = {{0}};
        program_t skp = {0};
        shader_t skm = {0}, plainm = {0};
        shader_t *list[] = {&skm, &plainm};
        skinframe_t frame = {0};
        galiasskin_t skin = {0};
        galiasinfo_t inf = {0}, rigid = {0};
        bone_vec4_t idx[1];
        vec4_t weight[1];
        model_t skmodel = {0}, csmodel = {0};
        unsigned int scanned = 0, plainjobs, i;
        skp.vert = skp.frag = (VkShaderModule)1;
        skp.name = "vmt/vertexlit";
        skp.stockvkprogram = true;
        skp.supportedpermutations = PERMUTATION_FOG | PERMUTATION_SKELETAL;
        skp.refs = 3;
        skm.remapto = &skm; skm.uses = 2; skm.numpasses = 1; skm.passes[0].prog = &skp;
        skm.passes[0].shaderbits = SBITS_MISC_DEPTHWRITE;
        skm.defaulttextures = &t;
        plainm = skm; plainm.remapto = &plainm;
        frame.shader = &skm; skin.numframes = 1; skin.frame = &frame;
        inf.numbones = 4; inf.ofs_skel_idx = idx; inf.ofs_skel_weight = weight; inf.numskins = 1; inf.ofsskins = &skin;
        rigid = inf; rigid.ofs_skel_weight = NULL;  // a rigid prop's skeleton positions, no weights: never posed
        skmodel.type = mod_alias; skmodel.loadstate = MLS_LOADED; skmodel.meshinfo = &inf;
        csmodel = skmodel; csmodel.meshinfo = &rigid;
        sh_config.max_gpu_bones = 256;
        vk_gpu_skinning.ival = 1;
        cl.model_csqcprecache[2] = &csmodel;
        VKBE_WarmFindPosed();
        assert(vkwarm_posedcount == 0);  // nothing precached yet but the rigid one
        cl.model_precache[3] = &skmodel;
        VKBE_WarmFindPosed();
        VKBE_WarmFindPosed();  // once per map: no duplicates
        assert(vkwarm_posedcount == 1 && vkwarm_posedset[0] == &skm && !vkwarm_posed);
        sky.vert = flakes.vert = depthprog.vert = NULL;
        vkwarm.count = 0; vkwarm.job = jobs; vkwarm.deadline = now + 100;
        r_shaders = list; r_numshaders = 1;
        VKBE_WarmVisibleMaterials(target, 0, false, false, 0, false, &scanned);
        assert(!vkwarm_posed && vkwarm.count >= 2 && !(vkwarm.count & 1));
        for (i = 0; i < vkwarm.count; i += 2)
        {   // each plain key, then the same key posed
            assert(jobs[i].p == &skp && jobs[i + 1].p == &skp && !(jobs[i].perm & PERMUTATION_SKELETAL));
            assert(jobs[i + 1].perm == (jobs[i].perm | PERMUTATION_SKELETAL));
            assert(jobs[i + 1].flags == jobs[i].flags && jobs[i + 1].bits == jobs[i].bits);
        }
        plainjobs = vkwarm.count / 2;
        // An unposed material on the same program: plain keys only.
        vkwarm.count = 0; memset(vkwarm_hash, 0, sizeof(vkwarm_hash)); scanned = 0;
        r_shaders = list + 1; r_numshaders = 1;
        VKBE_WarmVisibleMaterials(target, 0, false, false, 0, false, &scanned);
        assert(vkwarm.count == plainjobs);
        for (i = 0; i < vkwarm.count; ++i)
            assert(!(jobs[i].perm & PERMUTATION_SKELETAL));
        // Too many bones for the GPU and no per-surface map: the CPU poses it, so no SKELETAL keys.
        inf.numbones = 300;
        VKBE_WarmFindPosed();
        assert(vkwarm_posedcount == 0);
        inf.numbones = 300; inf.mappedbones = 40;
        VKBE_WarmFindPosed();
        assert(vkwarm_posedcount == 1);
        // vk_gpu_skinning 0: nothing posed on the GPU, nothing predicted.
        vk_gpu_skinning.ival = 0;
        VKBE_WarmFindPosed();
        assert(vkwarm_posedcount == 0);
        cl.model_precache[3] = NULL; cl.model_csqcprecache[2] = NULL;
        vkwarm.job = NULL; vkwarm.count = 0; memset(vkwarm_hash, 0, sizeof(vkwarm_hash));
        puts("PASS: P2487 posed materials from loaded skeletal models (GPU bone limit, mapped surfaces, switch off), SKELETAL key after each plain one");
    }

    {   // P2574: first four distinct main-view scrolling fades, not per-capture keys.
        struct vk_warmjob jobs[VK_WARM_JOBS] = {{0}};
        program_t layer[7] = {0};
        shader_t material[8] = {0}, *list[8];
        texnums_t plaintex = {0};
        unsigned int scanned = 0, fades = 0;
        for (int i = 0; i < 8; i++) {
            program_t *prog = &layer[i ? i-1 : 0];
            prog->stockvkprogram = true; prog->refs = 3; prog->vert = prog->frag = (VkShaderModule)1;
            prog->name = i == 2 ? "vmt/twotexture#SCROLL=1,0#FRAMES=2" : "vmt/twotexture#SCROLL2=0,-1";
            list[i] = material[i].remapto = &material[i];
            material[i].passes[0].prog = prog; material[i].uses = material[i].numpasses = 1;
            material[i].defaulttextures = &plaintex; material[i].flags = SHADER_CULL_FRONT;
            material[i].passes[0].shaderbits = SBITS_MISC_DEPTHWRITE | SBITS_MISC_FULLRATE;
            if (i == 3) material[i].passes[0].shaderbits |= SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE;
        }
        r_shaders = list; r_numshaders = 8; vkwarm.count = 0; vkwarm.job = jobs; vkwarm.deadline = now + 100;
        memset(vkwarm_hash, 0, sizeof(vkwarm_hash));
        VKBE_WarmVisibleMaterials(0,0,false,true,target,false,&scanned);
        for (unsigned int j = 0; j < vkwarm.count; ++j)
            if ((jobs[j].bits & SBITS_BLEND_BITS) == (SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA)) {
                assert(jobs[j].p != &layer[1] && jobs[j].p != &layer[2]);
                assert(!jobs[j].perm && jobs[j].flags == SHADER_CULL_FRONT && (jobs[j].bits & SBITS_MISC_FULLRATE));
                fades++;
            }
        assert(fades == 4);
        puts("PASS: P2574 main-view scrolling fades, no duplicate or reflected expansion");
        // P2637: both scroll layers can fade in fog. Keep the cap and respect $nofog.
        for (int i = 0; i < 7; ++i) layer[i].supportedpermutations = PERMUTATION_FOG;
        material[4].materialnofog = true;
        vkwarm.count = scanned = fades = 0;
        memset(vkwarm_hash, 0, sizeof(vkwarm_hash));
        VKBE_WarmVisibleMaterials(target,0,true,true,0,false,&scanned);
        for (unsigned int j = 0; j < vkwarm.count; ++j)
            if ((jobs[j].bits & SBITS_BLEND_BITS) == (SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA)) {
                assert(jobs[j].perm == (target | (jobs[j].p == &layer[3] ? 0 : PERMUTATION_FOG)));
                assert(jobs[j].flags == SHADER_CULL_FRONT);
                ++fades;
            }
        assert(fades == 4);
        puts("PASS: P2637 fogged and no-fog fades, glow depth override and mirrored line keys");
        // P2648: defaultskin outside the menu uses a plain world target. Two
        // references to the same loaded program must only add one such key.
        layer[0].name="defaultskin";
        r_numshaders=2;
        vkwarm.count=scanned=0;
        memset(vkwarm_hash,0,sizeof(vkwarm_hash));
        VKBE_WarmVisibleMaterials(target,0,true,true,0,true,&scanned);
        unsigned int plainkeys=0;
        for (unsigned int j=0; j<vkwarm.count; ++j)
            if (jobs[j].p==&layer[0]) {
                assert(jobs[j].flags==8 && jobs[j].bits==0x410012);
                assert(jobs[j].perm==(target|PERMUTATION_FOG));
                ++plainkeys;
            }
        assert(plainkeys==1);
        layer[0].name="ftesurf_smoke#FOUT=0.5#SFS=0.7";
        vkwarm.count=scanned=0;
        memset(vkwarm_hash,0,sizeof(vkwarm_hash));
        VKBE_WarmVisibleMaterials(target,0,false,true,0,true,&scanned);
        unsigned int smoke=0;
        for (unsigned int j=0; j<vkwarm.count; ++j)
            if (jobs[j].p==&layer[0]) {
                assert(jobs[j].flags==0x40 && jobs[j].bits==0x400062);
                smoke |= jobs[j].perm==target ? 1 : !jobs[j].perm ? 2 : 4;
            }
        assert(smoke==3);
        layer[0].name="vmt/animated#ADDITIVE#ANIMRATE=30.000000#UNLIT=1";
        material[0].passes[0].shaderbits=0x400025;
        material[0].sort=SHADER_SORT_ADDITIVE;
        assert(VKBE_WarmSourceMaterial(material,target,0,false)==1);
        assert(jobs[vkwarm.count-1].bits==0x400025 && jobs[vkwarm.count-1].perm==target);
        // A model's constant-colour wire mesh need not have any world batch.
        // Keep non-wire and remapped materials out of this path.
        material[0].passes[0].prog=material[1].passes[0].prog=NULL;
        material[0].passes[0].shaderbits=SBITS_MISC_FULLRATE | SBITS_MISC_DEPTHWRITE;
        material[0].passes[0].flags=material[1].passes[0].flags=SHADER_PASS_NOCOLORARRAY;
        material[1].passes[0].shaderbits=0x410012;
        material[0].wireframe=true;
        shaderstate.programfixedemu[1]=&layer[0];
        vk.fillmodenonsolid=true;
        vkwarm.count=scanned=0;
        memset(vkwarm_hash,0,sizeof(vkwarm_hash));
        VKBE_WarmVisibleMaterials(target,0,false,false,0,false,&scanned);
        unsigned int lines=0;
        for (unsigned int j=0; j<vkwarm.count; ++j)
            if (jobs[j].p==&layer[0]) {
                assert(jobs[j].bits==0x410000 && jobs[j].flags==8);
                assert(jobs[j].perm==(target|PERMUTATION_MATERIAL_LINES));
                ++lines;
            }
        assert(lines==1);
        material[0].remapto=&material[1];
        assert(!VKBE_WarmProglessMaterial(material,0,0,false));
        vk.fillmodenonsolid=false;
        shaderstate.programfixedemu[1]=NULL;
        puts("PASS: P2648 world skin, line materials and props, sun glow, animated signs and smoke in water");
    }
    {   // P2503: a masked prop's sun caster -- its depth override, clamped, in the sun atlas -- when the sun casts
        struct vk_warmjob jobs[VK_WARM_JOBS] = {{0}};
        program_t mp = {0}, dp = {0};
        shader_t mm = {0}, ov = {0};
        shader_t *list[] = {&mm};
        unsigned int scanned = 0, i, found = 0, faces = 0;
        shader_t fallback = {0};
        program_t solid = {0};
        solid.name = "depthonly"; solid.stockvkprogram = true; solid.vert = solid.frag = (VkShaderModule)1;
        fallback.prog = &solid; fallback.numpasses = 1;
        fallback.passes[0].shaderbits = SBITS_MASK_RED | SBITS_MASK_GREEN | SBITS_MASK_BLUE | SBITS_MISC_DEPTHWRITE;
        shaderstate.depthonly = &fallback;
        mp.vert = mp.frag = dp.vert = dp.frag = (VkShaderModule)1;
        mp.name = "vmt/vertexlit#MASK=0.5"; mp.stockvkprogram = true; mp.supportedpermutations = PERMUTATION_FOG; mp.refs = 3;
        dp.name = "depthonly#ALPHASHADOW#MASK=0.5"; dp.stockvkprogram = true;
        mm.remapto = &mm; mm.uses = 2; mm.numpasses = 1; mm.passes[0].prog = &mp; mm.defaulttextures = &t;
        mm.passes[0].shaderbits = SBITS_MISC_DEPTHWRITE; mm.flags = SHADER_CULL_FRONT;
        ov.numpasses = 1; ov.prog = &dp; ov.passes[0].shaderbits = SBITS_MISC_DEPTHWRITE;
        mm.bemoverrides[bemoverride_depthonly] = &ov;
        sky.vert = flakes.vert = depthprog.vert = NULL;
        r_shaders = list; r_numshaders = 1;
        vk.depthclamp = true; sun_expected = true;
        vkwarm.count = 0; vkwarm.job = jobs; vkwarm.deadline = now + 100; memset(vkwarm_hash, 0, sizeof(vkwarm_hash));
        VKBE_WarmVisibleMaterials(target, 0, false, false, 0, false, &scanned);
        for (i = 0; i < vkwarm.count; ++i)
            if (jobs[i].p == &dp)
            {
                assert(jobs[i].perm == (PERMUTATION_BEM_DEPTHONLY | PERMUTATION_SUN_DEPTH_CLAMP));
                assert(jobs[i].bits & SBITS_MISC_DEPTHWRITE);
                faces |= jobs[i].flags;
                ++found;
            }
        assert(found == 2 && faces == (SHADER_CULL_FRONT | SHADER_CULL_BACK));
        assert(jobs[0].p == &solid && !jobs[0].flags && jobs[0].bits == fallback.passes[0].shaderbits);
        assert(jobs[0].perm == (PERMUTATION_BEM_DEPTHONLY | PERMUTATION_SUN_DEPTH_CLAMP));
        // No depth clamp (the caster would not be drawn clamped) or no sun expected: no caster key.
        vk.depthclamp = false;
        vkwarm.count = 0; memset(vkwarm_hash, 0, sizeof(vkwarm_hash)); scanned = 0;
        VKBE_WarmVisibleMaterials(target, 0, false, false, 0, false, &scanned);
        for (i = 0; i < vkwarm.count; ++i)
            assert(jobs[i].p != &dp && jobs[i].p != &solid);
        vk.depthclamp = true; sun_expected = false;
        vkwarm.count = 0; memset(vkwarm_hash, 0, sizeof(vkwarm_hash)); scanned = 0;
        VKBE_WarmVisibleMaterials(target, 0, false, false, 0, false, &scanned);
        for (i = 0; i < vkwarm.count; ++i)
            assert(jobs[i].p != &dp && jobs[i].p != &solid);
        shaderstate.depthonly = NULL;
        vk.depthclamp = false;
        vkwarm.job = NULL; vkwarm.count = 0; memset(vkwarm_hash, 0, sizeof(vkwarm_hash));
        puts("PASS: P2503 masked prop sun caster keys (depth override, clamped, material culling) only with a clamped sun");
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
