#!/usr/bin/env python3
"""CPU and SPIR-V checks for Vulkan's camera-visible Source sun cutout caster.

Run: CPATH=<Vulkan SDK include> python3 tools/test_vk_source_sun_masked_world.py
Also requires spirv-val, spirv-dis, spirv-opt, and glslangValidator in PATH.
No Vulkan device or game assets are used.
"""
import ast
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
ENGINE = ROOT / 'engine'
VK = (ENGINE / 'vk/vk_backend.c').read_text()
VMT = (ROOT / 'plugins/hl2/mat_vmt.c').read_text()
CC = shlex.split(os.environ.get('CC', 'cc'))


def between(text, start, end):
    return text.split(start, 1)[1].split(end, 1)[0]


def run(*args, **kwargs):
    return subprocess.run(args, check=True, text=True, **kwargs)


def test_draw(d):
    # Compile the production admission/draw functions and real engine types.
    # Fake only the GPU-facing batch preparation and draw calls.
    fixture = r'''
#define _GNU_SOURCE
#include "quakedef.h"
#include "vkrenderer.h"
#include "shader.h"
#include "com_mesh.h"
#include <assert.h>
#include <stdarg.h>
#define Q_strncasecmp strncasecmp
#define Q_strcasestr strcasestr
#define Q_snprintfz snprintf
int LongSwap(int v) { return __builtin_bswap32(v); }
float FloatSwap(float v) { union { float f; uint32_t u; } bits = {.f = v}; bits.u = __builtin_bswap32(bits.u); return bits.f; }
entity_t r_worldentity;
texid_t r_blackimage, r_whiteimage;
cvar_t vk_source_sun_reuse;	// 0 in the tests of old: names change under them
char *VARGS va(const char *fmt, ...) {
    static char str[128];
    va_list args;
    va_start(args, fmt);
    vsnprintf(str, sizeof(str), fmt, args);
    va_end(args);
    return str;
}
static int draws[RQUANT_MAX];
#define rquant draws
static struct { batch_t *curbatch; texnums_t *curtexnums; } shaderstate;
static void VKBE_PrepareBatch(batch_t *batch) {
    shaderstate.curbatch = batch;
    shaderstate.curtexnums = batch->skin ? batch->skin : batch->shader->defaulttextures;
}
static void BE_DrawMeshChain_Internal(void) { ++rquant[RQUANT_DRAWS]; }
static int build;
static batch_t *geometry;
refdef_t r_refdef;
cvar_t r_drawentities;
entity_t *cl_visedicts;
int cl_numvisedicts;
vec3_t vpn;
float R_SourceLODMetric(float z) { return z; }
void R_GAlias_DrawBatch(batch_t *b) {
    ++build; b->buildmeshes = NULL;
    if (geometry) { b->mesh=geometry->mesh; b->vbo=geometry->vbo; }
}
static void unexpected(batch_t *b) { (void)b; abort(); }
'''
    alpha_formats = 'qboolean Image_FormatHasAlpha(' + between(
        (ENGINE / 'client/image.c').read_text(), 'qboolean Image_FormatHasAlpha(', '\n}\n') + '\n}\n'
    args = 'static float VK_ShaderReadArgument(' + between(
        VK, 'static float VK_ShaderReadArgument(', '\n}\n') + '\n}\n'
    program_is = 'static qboolean VKBE_SourceSunProgramIs(' + between(
        VK, 'static qboolean VKBE_SourceSunProgramIs(', '\n}\n') + '\n}\n'
    # P2940: what a program's name says, kept with it
    program_is += '#define SUNNAME_READ ' + between(VK, '#define SUNNAME_READ ', '\n}\n') + '\n}\n'
    # The definition, not P2388's forward declaration above it.
    opaque_head = 'static qboolean VKBE_SourceSunOpaque(const batch_t *batch, const shader_t *shader, const program_t *program, unsigned int bits)\n{'
    opaque = opaque_head + between(VK, opaque_head, '\n}\n') + '\n}\n'
    draw = 'struct vk_sun_walk' + between(VK, 'struct vk_sun_walk', 'static int VKBE_SourceSunDrawCasters(')  # with VKBE_SourceSunCasts
    # Off-camera solid surfaces (tree trunks) go to the ordinary prop caster walk.
    # Stub it here: count the batches handed over, draw nothing.
    draw += """struct vk_sun_world_chunk;
/* The per-cascade cull (vk_sun_cellcull) stays off here: radius 0 never reaches these. */
static void VKBE_EntityMatrices(const entity_t *e, const model_t *mod, float *m, float *mvp)
{ (void)e; (void)mod; (void)m; (void)mvp; assert(!"cell cull is off in this fixture"); }
static qboolean VKBE_SunPropOutside(const batch_t *b, const mesh_t *m, const float *mvp, float radius)
{ (void)b; (void)m; (void)mvp; (void)radius; assert(!"cell cull is off in this fixture"); return false; }
static qboolean VKBE_SunPropKnownOutside(const batch_t *b, float radius)
{ (void)b; (void)radius; assert(!"cell cull is off in this fixture"); return false; }
static int sun_casters;
static const vec3_t sun_origin = {0, 0, 0};
static const vec3_t sun_axes[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
static unsigned int sun_counter;
static int VKBE_SourceSunDrawCasters(struct vk_sun_walk walk, qboolean props, const struct vk_sun_world_chunk **selected, int count, const unsigned int *marks,
	const vec3_t origin, const vec3_t axes[3], float radius, unsigned int *culled, unsigned int *brief, unsigned int *clipped)
{
	(void)selected; (void)count; (void)marks; (void)origin; (void)axes; (void)radius; (void)culled; (void)brief; (void)clipped;
	assert(props);
	while (VKBE_SourceSunNext(&walk))
		++sun_casters;
	return 0;
}
#define DRAW_CARDS(c, n) VKBE_SourceSunDrawCards(c, n, vk_source_sun_reuse.ival != 0, sun_origin, sun_axes, 1.0f, &sun_counter, &sun_counter, &sun_counter)
"""
    draw += 'static texid_t VKBE_SourceSunMaskedTexture(' + between(
        VK, 'static texid_t VKBE_SourceSunMaskedTexture(', '#include "vk_source_sun_world.h"')
    draw += 'struct vk_sun_card\n{' + between(VK, 'struct vk_sun_card\n{', 'static float VKBE_SourceSunSetting(')
    # Exercise both threshold emitters from the real VMT generator, with a
    # synthetic parsed state (no VMT loader, VTF or shader parser mocked as real).
    colour_mask = 'if (st->alphatest)\n\t{\n\t\tchar maskarg[64];' + between(
        VMT, 'if (st->alphatest)\n\t{\n\t\tchar maskarg[64];', '\n\n\tif (st->nofog)')
    depth_emit = between(VMT, 'the whole card: a solid quad of shadow under every bush).\n', '\n\t//FTESurf Patch 188:')
    emit = r'''
#define Q_strlcat(dest, src, size) strcat(dest, src)
#define Q_strlcatfz(dest, off, size, ...) (*(off) += snprintf((dest)+*(off), (size)-*(off), __VA_ARGS__))
struct fixture_vmt { unsigned alphatest, nobasetex, additive, animpass, translucent_vmt, envfrombase, selfillum;
    float alphatestref; struct {const char *name;} tex[1]; };
static unsigned VMT_TextureHasAlpha(const char *name) { return !!*name; }
static const char *VMT_BaseImage(struct fixture_vmt *st) { return st->tex[0].name; }
static char script[512], progargs[128];
static void emit(struct fixture_vmt *st) {
    size_t offset = 0;
    *script = *progargs = 0;
''' + colour_mask + '\n' + depth_emit + '\n}\n'
    tests = r'''
// Existing single-batch rejection cases also exercise the linked tail.
#define VKBE_SourceSunDrawMaskedWorld(list) VKBE_SourceSunDrawMasked((struct vk_sun_walk){.tail=(list)}, false)
#define CARDS(b) VKBE_SourceSunDrawMasked((struct vk_sun_walk){.tail=(b)}, true)
int main(void) {
    // Shader blob values follow NUL-terminated names, not aligned words.
    union { int align; unsigned char bytes[32]; } blob;
    unsigned char *odd=blob.bytes+1;
    float expected_f[]={BigFloat(-0.5f),BigFloat(2.0f),BigFloat(1.25f)};
    int expected_i[]={BigLong(1),BigLong(1)};
    memset(blob.bytes,0xaa,sizeof(blob.bytes));
    assert(VK_ShaderReadArgument("ftesurf_motes#GAIN=-0.5, 2,1.25", "gain", 'F', 3, odd));
    assert(!memcmp(odd,expected_f,sizeof(expected_f)) && odd[-1]==0xaa && odd[12]==0xaa);
    assert(VK_ShaderReadArgument("defaultsprite#TWICE#FOG", "twice", 'B', 2, odd));
    assert(!memcmp(odd,expected_i,sizeof(expected_i)) && odd[-1]==0xaa);
    expected_i[0]=BigLong(-3);expected_i[1]=BigLong(0x1234);
    assert(VK_ShaderReadArgument("prog#ints=-3,0x1234", "ints", 'I', 2, odd));
    assert(!memcmp(odd,expected_i,sizeof(expected_i)));
    assert(!VK_ShaderReadArgument("prog#INTS2", "ints", 'I', 1, odd));
    assert(!memcmp(odd,expected_i,sizeof(expected_i)));
    puts("PASS: packed odd-address Vulkan shader arguments and endian conversion");
    shader_t base = {0}, depth = {0};
    program_t color = {0}, program = {0};
    image_t tex = {.status = TEX_LOADED, .format = PTI_BC3_RGBA};
    vk_image_t image = {.type = PTI_2D, .view = (VkImageView)1, .sampler = (VkSampler)1,
        .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    texnums_t mask = {.base = &tex}, other = {0};
    mesh_t mesh = {0}, *meshes[] = {&mesh};
    vbo_t vbo = {0};
    batch_t batch = {.ent = &r_worldentity, .shader = &base, .vbo = &vbo, .mesh = meshes, .meshes = 1};
    char color_name[256], depth_name[256], map[128];
    struct fixture_vmt material = {.alphatest = 1, .tex = {{"materials/fixture/fence.vtf"}}};
    const float refs[] = {0.0f, 0.3f, 0.001f, 2.0f};
    const float expected[] = {0.5f, 0.3f, 0.01f, 0.99f};
    tex.vkimage = &image;
    strcpy(base.name, "fixture/fence");
    snprintf(depth.name, sizeof(depth.name), "fixture/fence_mode%i", bemoverride_depthonly);
    base.remapto = &base;
    base.sort = SHADER_SORT_OPAQUE;
    base.numpasses = depth.numpasses = 1;
    base.passes[0].shaderbits = depth.passes[0].shaderbits = SBITS_MISC_DEPTHWRITE | SBITS_MISC_FULLRATE;
    base.prog = &color;
    depth.prog = &program;
    base.defaulttextures = depth.defaulttextures = &mask;
    depth.usageflags = SUR_FORCEFALLBACK;
    base.bemoverrides[bemoverride_depthonly] = &depth;
    color.defaulttextures = program.defaulttextures = 1u << S_DIFFUSE;
    program.vert = program.frag = (VkShaderModule)1;
    color.stockvkprogram = program.stockvkprogram = 1;
    vbo.coord.vk.buff = vbo.indicies.vk.buff = vbo.texcoord.vk.buff = (VkBuffer)1;
    color.name = color_name;
    program.name = depth_name;
    for (unsigned i = 0; i < sizeof(refs)/sizeof(*refs); ++i) {
        float actual;
        material.alphatestref = refs[i];
        emit(&material);
        snprintf(color_name, sizeof(color_name), "vmt/lightmapped%s", progargs);
        assert(sscanf(script, " bemode depthonly { program \"%255[^\"]\" diffusemap \"%127[^\"]\"", depth_name, map) == 2);
        assert(!strcmp(map, material.tex[0].name));
        assert(VK_ShaderReadArgument(program.name, "mask", 'F', 1, &actual));
        assert(BigFloat(actual) == expected[i]);
        assert(VKBE_SourceSunDrawMaskedWorld(&batch) == 1);
        assert(!VKBE_SourceSunOpaque(&batch, &base, &color, base.passes[0].shaderbits));
        assert(!shaderstate.curbatch);
    }
    base.sort = SHADER_SORT_SEETHROUGH;
    assert(VKBE_SourceSunDrawMaskedWorld(&batch) == 1);
    {
        batch_t inputs[12], *storage[12];
        for (int i=0; i<12; ++i) {
            inputs[i]=batch;
            inputs[i].next=i<11 ? &inputs[i+1] : NULL;
            inputs[i].firstmesh=!(i%3);
        }
        for (int cap=0; cap<=12; ++cap) {
            struct vk_sun_walk walk=VKBE_SourceSunVisible(inputs,storage,cap);
            assert(walk.left==(unsigned)(cap<8?cap:8));
            for (int cell=0; cell<4; ++cell) {
                struct vk_sun_walk cursor=walk;
                int i=0;
                batch_t *entry;
                while ((entry=VKBE_SourceSunNext(&cursor))) {
                    if (entry->meshes<=entry->firstmesh) continue;
                    while (!(i%3)) ++i;
                    assert(entry==&inputs[i++]);
                }
                assert(i==12 && VKBE_SourceSunDrawMasked(walk,false)==8);
            }
            for (int i=0;i<12;++i) assert(inputs[i].next==(i<11 ? &inputs[i+1] : NULL));
            tex.status=TEX_FAILED;
            assert(!VKBE_SourceSunDrawMasked(walk,false));
            tex.status=TEX_LOADED;
        }
        puts("PASS: ordered four-cell world walks, every overflow boundary, mask revalidation, next preserved");
    }
#define REJECT(field, value) do { __typeof__(field) previous = (field); (field) = (value); \
    assert(VKBE_SourceSunDrawMaskedWorld(&batch) == 0); (field) = previous; } while (0)
    REJECT(batch.firstmesh, 1);
    REJECT(batch.ent, NULL);
    REJECT(batch.flags, BEF_NOSHADOWS);
    REJECT(vbo.texcoord.vk.buff, VK_NULL_HANDLE);
    REJECT(base.bemoverrides[bemoverride_depthonly], NULL);
    REJECT(depth.usageflags, 0);
    depth.name[0] = 'X';
    assert(VKBE_SourceSunDrawMaskedWorld(&batch) == 0);
    depth.name[0] = base.name[0];
    REJECT(base.flags, SHADER_BLEND);
    REJECT(base.passes[0].shaderbits, SBITS_DSTBLEND_ONE | SBITS_MISC_DEPTHWRITE);
    REJECT(color.name, "vmt/lightmapped#MASK=0.99#MASKLT#SCROLL=1,0");
    REJECT(color.name, "vmt/lightmapped#MASK=0.99#MASKLT#SEAMLESS=1");
    REJECT(color.name, "vmt/lightmapped#MASK=0.99#MASKLT#MIPFADE");
    REJECT(color.name, "vmt/lightmapped");
    REJECT(program.name, NULL);
    REJECT(program.name, "depthonly");
    REJECT(program.name, "depthonly#ALPHASHADOW#MASK=0.99");
    REJECT(program.name, "depthonly#ALPHASHADOW#MASK=0.5#MASKLT");
    color.stockvkprogram = 0;
    assert(VKBE_SourceSunDrawMaskedWorld(&batch) == 0);
    color.stockvkprogram = 1;
    program.stockvkprogram = 0;
    assert(VKBE_SourceSunDrawMaskedWorld(&batch) == 0);
    program.stockvkprogram = 1;
    REJECT(program.name, "otherdepth#ALPHASHADOW#MASK=0.99#MASKLT");
    REJECT(program.defaulttextures, 0);
    REJECT(program.frag, VK_NULL_HANDLE);
    REJECT(tex.status, TEX_FAILED);
    REJECT(tex.format, PTI_BC1_RGB);
    REJECT(image.layout, VK_IMAGE_LAYOUT_UNDEFINED);
    REJECT(image.sampler, VK_NULL_HANDLE);
    REJECT(image.view, VK_NULL_HANDLE);
    REJECT(batch.skin, &other);
    base.sort = SHADER_SORT_OPAQUE;
    base.bemoverrides[bemoverride_depthonly] = NULL;
    assert(!VKBE_SourceSunOpaque(&batch, &base, &color, base.passes[0].shaderbits));
    color.name = "vmt/lightmapped";
    assert(VKBE_SourceSunOpaque(&batch, &base, &color, base.passes[0].shaderbits));
    material.alphatest = 0;
    material.translucent_vmt = 1;
    emit(&material);
    assert(*script && !*progargs);
    assert(sscanf(script, " bemode depthonly { program \"%255[^\"]\" diffusemap \"%127[^\"]\"", depth_name, map) == 2);
    static model_t model;
    static entity_t tree;
    tree.model=&model; model.type=mod_alias;
    batch.ent=&tree; batch.buildmeshes=R_GAlias_DrawBatch;
    base.bemoverrides[bemoverride_depthonly]=&depth;
    base.sort=SHADER_SORT_BLEND; base.flags=SHADER_BLEND;
    base.passes[0].shaderbits=SBITS_SRCBLEND_SRC_ALPHA|SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
    color.name="vmt/unlit#ALPHA";
    assert(!VKBE_SourceSunDrawMaskedWorld(&batch));
    assert(CARDS(&batch)==1 && build==1 && batch.buildmeshes==R_GAlias_DrawBatch);
#define NO_CARD(field,value) do { __typeof__(field) saved=(field); (field)=(value); assert(!CARDS(&batch)); (field)=saved; } while(0)
    NO_CARD(batch.ent,&r_worldentity); NO_CARD(model.type,mod_brush);
    NO_CARD(batch.flags,BEF_NOSHADOWS); NO_CARD(tree.flags,RF_NOSHADOW);
    NO_CARD(model.engineflags,MDLF_NOSHADOWS); NO_CARD(batch.buildmeshes,unexpected);
    NO_CARD(base.bemoverrides[bemoverride_depthonly],NULL);
    NO_CARD(base.passes[0].shaderbits,SBITS_SRCBLEND_SRC_ALPHA|SBITS_DSTBLEND_ONE);
    NO_CARD(color.name,"vmt/lightmapped"); NO_CARD(color.name,"vmt/unlit#SCROLL=1");
    NO_CARD(program.name,"depthonly#ALPHASHADOW#MASK=0.01#MASKLT");
    NO_CARD(tex.format,PTI_BC1_RGB); NO_CARD(image.sampler,VK_NULL_HANDLE);
    NO_CARD(batch.skin,&other); NO_CARD(vbo.numbones,1); NO_CARD(vbo.texcoord.vk.buff,VK_NULL_HANDLE);
    assert(CARDS(&batch)==1 && !shaderstate.curbatch);
    puts("PASS: masked translucent alias, override texture, lazy builder isolation, invalid cards rejected");
    static galiasinfo_t surf;
    static galiasskin_t skin;
    static skinframe_t frame;
    struct vk_sun_card cards[2] = {0};
    geometry=&batch;
    model.engineflags=MDLF_SOURCEPITCH|MDLF_SOURCELOD;
    model.loadstate=MLS_LOADED; model.meshinfo=&surf;
    surf.numindexes=3; surf.ofsskins=&skin; surf.numskins=1;
    surf.mindist=3; surf.maxdist=9; vpn[0]=1;
    skin.numframes=1; skin.frame=&frame; frame.shader=&base;
    tree.rtype=RT_MODEL; tree.origin[0]=3;
    cl_visedicts=&tree; cl_numvisedicts=1; r_drawentities.ival=1;
    assert(!VKBE_SourceSunCards(cards,1)); // never duplicate main-view colour
    tree.flags=RF_SHADOWONLY;
    assert(VKBE_SourceSunCards(cards,1)==1 && cards[0].ent==&tree && cards[0].shader==&base);
    assert(!cards[1].ent && !VKBE_SourceSunCards(cards,0));
    assert(DRAW_CARDS(cards,1)==1 && !shaderstate.curbatch);
#define SKIP_CARD(field,value) do { __typeof__(field) saved=(field); (field)=(value); assert(!VKBE_SourceSunCards(cards,1)); (field)=saved; } while(0)
    SKIP_CARD(r_refdef.firstvisedict,1); SKIP_CARD(r_drawentities.ival,0);
    SKIP_CARD(tree.flags,RF_SHADOWONLY|RF_NOSHADOW); SKIP_CARD(tree.origin[0],9);
    SKIP_CARD(model.engineflags,0); SKIP_CARD(tree.forcedshader,&base);
    SKIP_CARD(skin.numframes,2); SKIP_CARD(base.sort,SHADER_SORT_NEAREST);
    base.sort=SHADER_SORT_OPAQUE;
    base.passes[0].shaderbits=SBITS_MISC_DEPTHWRITE;
    assert(!CARDS(&batch)); // no implicit half-mask for an opaque pass
    color.name="vmt/vertexlit#MASK=0.500000#MASKLT";
    assert(CARDS(&batch)==1 && DRAW_CARDS(cards,1)==1);
    {   // a solid off-camera surface (no depth mask) is handed to the solid caster walk once
        const shader_t *depth=base.bemoverrides[bemoverride_depthonly];
        int before=sun_casters;
        base.bemoverrides[bemoverride_depthonly]=NULL;
        assert(VKBE_SourceSunCards(cards,1)==1 && DRAW_CARDS(cards,1)==0 && sun_casters==before+1);
        base.bemoverrides[bemoverride_depthonly]=(shader_t *)depth;
    }
    NO_CARD(color.name,"vmt/vertexlit#MASK=0.25#MASKLT");
    NO_CARD(base.passes[0].shaderbits,0);
    {   // a translucent surface still needs its depth mask (never a solid quad); opaque ones are solid casters (above)
        __typeof__(base.sort) sort=base.sort;
        base.sort=SHADER_SORT_BLEND;
        SKIP_CARD(base.bemoverrides[bemoverride_depthonly],NULL);
        base.sort=sort;
    }
    puts("PASS: isolated shadow-only surface, scene slice, LOD, skin and capacity guards");
    {   // P2940: names read once say the same as names read each time; lists filtered once a frame draw what the walks did
        static const char *const names[]={"vmt/lightmapped","vmt/lightmapped#MASK=0.3#MASKLT","vmt/unlit#ALPHA","vmt/unlitreflect","vmt/vertexlit#mask=0.5",
            "vmt/transition#SCROLL=1,0","depthonly#ALPHASHADOW#MASK=0.99#MASKLT","depthonly","vmt/vertexlit#MIPFADE","vmt/vertexlitx","vmt/lightmapped#ALPHA=0.5"};
        batch_t inputs[12], *storage[12];
        char *was=color.name;
        for (unsigned i=0; i<sizeof(names)/sizeof(*names); ++i) {
            program_t p={0}; unsigned a,b,c;
            p.name=(char *)names[i];
            vk_source_sun_reuse.ival=0; a=VKBE_SunNameFacts(&p);
            vk_source_sun_reuse.ival=4; b=VKBE_SunNameFacts(&p); c=VKBE_SunNameFacts(&p);
            assert(a==b && b==c && (a&SUNNAME_READ));
        }
        for (int i=0; i<12; ++i) { inputs[i]=batch; inputs[i].next=i<11 ? &inputs[i+1] : NULL; inputs[i].firstmesh=!(i%3); inputs[i].flags=i%4==1 ? BEF_NOSHADOWS : 0; }
        for (int cap=0; cap<=12; ++cap) {
            struct vk_sun_walk all={.tail=inputs}, some;
            int full;
            vk_source_sun_reuse.ival=0; color.sunfacts=program.sunfacts=0;
            full=VKBE_SourceSunDrawMasked(all,true);
            vk_source_sun_reuse.ival=4;
            some=VKBE_SourceSunCasters(all,true,true,storage,cap);
            assert(full==6 && some.sure==(cap>=full) && VKBE_SourceSunDrawMasked(some,true)==full && VKBE_SourceSunDrawMasked(some,true)==full);
        }
        tree.flags=RF_SHADOWONLY; vk_source_sun_reuse.ival=4;
        assert(VKBE_SourceSunCards(cards,1)==1 && VKBE_SourceSunCastingCards(cards,1)==1 && DRAW_CARDS(cards,1)==1);
        batch.flags=0; model.engineflags|=MDLF_NOSHADOWS; assert(!VKBE_SourceSunCastingCards(cards,1)); model.engineflags&=~MDLF_NOSHADOWS;
        color.name=was; color.sunfacts=program.sunfacts=0; vk_source_sun_reuse.ival=0;
        puts("PASS: names read once, lists of casters filtered once, every overflow boundary");
    }
    material.additive = 1;
    emit(&material);
    assert(!*script);
    puts("PASS: authored VMT threshold emission (default/custom/clamped), draw admission and fallback rejection");
}
'''
    src = d / 'vk_source_sun_masked_world.c'
    src.write_text(fixture + alpha_formats + args + program_is + opaque + draw + emit + tests)
    run(*CC, '-std=gnu11', '-DVKQUAKE', '-DMULTITHREAD', '-Wall', '-Wextra', '-Werror', '-DCONFIG_FILE_NAME=config_fteqw.h',
        *(f'-I{ENGINE / sub}' for sub in ('client', 'common', 'gl', 'server', 'vk', 'qclib', 'd3d')),
        str(src), '-o', str(d / 'test'))
    run(str(d / 'test'))


def test_spirv(d):
    header = (ENGINE / 'gl/r_bishaders.h').read_text()
    entry = between(header, '{QR_VULKAN, -1, "depthonly",\n', '},')
    embedded = b''.join(ast.literal_eval('b' + line) for line in entry.splitlines())
    shader_dir = ENGINE / 'shaders'
    run(*CC, '-DMULTITHREAD', str(shader_dir / 'makevulkanblob.c'), '-o', str(d / 'makevulkanblob'))
    (d / 'sys').symlink_to(shader_dir / 'vulkan/sys', target_is_directory=True)
    (d / 'depthonly.glsl').write_bytes((shader_dir / 'vulkan/depthonly.glsl').read_bytes())
    run(str(d / 'makevulkanblob'), './depthonly.glsl', 'depthonly.fvb', cwd=d,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    for name, blob in [('embedded', embedded), ('rebuilt', (d / 'depthonly.fvb').read_bytes())]:
        magic, version, textures, samplers, perms, args, size, vert, nv, frag, nf = struct.unpack_from('<4s10I', blob)
        # P2487: SKELETAL (shader.h PERMUTATION_BIT_SKELETAL 4) is depthonly's one permutation
        assert (magic, version, textures, samplers, perms) == (b'\xffSPV', 1, 1 << 2, 0, 1 << 4)
        assert blob[args:args + size] == (b'\x01\0B1alphashadow\0\0\0\0\0'
            b'\x01\x01F1mask\0\xbf\x80\0\0\x01\x02B1masklt\0\0\0\0\0')
        assert vert + nv == frag and frag + nf == len(blob)
        for stage, data in [('vert', blob[vert:frag]), ('frag', blob[frag:])]:
            module = d / f'{name}.{stage}.spv'
            module.write_bytes(data)
            run('spirv-val', '--target-env', 'vulkan1.0', str(module))
            asm = run('spirv-dis', str(module), stdout=subprocess.PIPE).stdout
            # The prop shadow updater writes just the MVP. Reject any other
            # use of the entity block, including whole-block loads or escapes.
            entity = re.search(r'OpDecorate (%\w+) Binding 0\b', asm)[1]
            uses = [line.strip() for line in asm.splitlines() if re.search(rf'{entity}\b', line)
                    and not any(op in line for op in ('OpName ', 'OpDecorate ', 'OpVariable ', 'OpEntryPoint '))]
            if stage == 'vert':
                # P2487: the SKELETAL branch projects the posed position by the same MVP, a second access to it
                assert 1 <= len(uses) <= 2, uses
                for access in uses:
                    assert re.fullmatch(rf'%\w+ = OpAccessChain %_ptr_Uniform_mat4v4float {entity} %int_0', access)
                pointer = re.search(rf'{entity} = OpVariable (%\w+) Uniform\b', asm)[1]
                block = re.search(rf'{pointer} = OpTypePointer Uniform (%\w+)', asm)[1]
                assert re.search(rf'OpMemberDecorate {block} 0 Offset 0\b', asm)
                uv_in, = [var for var in re.findall(r'OpDecorate (%\w+) Location 1\b', asm)
                          if re.search(rf'^\s*{var} = OpVariable %\w+ Input$', asm, re.M)]
                uv_out, = [var for var in re.findall(r'OpDecorate (%\w+) Location 0\b', asm)
                           if re.search(rf'^\s*{var} = OpVariable %\w+ Output$', asm, re.M)]
                uv = re.search(rf'(%\w+) = OpLoad %v2float {uv_in}\b', asm)[1]
                assert f'OpStore {uv_out} {uv}' in asm
            else:
                assert not uses, uses
                sampler = re.search(r'OpDecorate (%\w+) Binding 2\b', asm)[1]
                assert f'OpDecorate {sampler} DescriptorSet 0' in asm
                assert re.search(rf'{sampler} = OpVariable %\w+ UniformConstant', asm)
                assert 'OpExecutionMode %main EarlyFragmentTests' not in asm
                assert 'OpImageSampleImplicitLod' in asm and 'OpKill' in asm
                for mode in (False, True):
                    specialized = d / 'specialized.spv'
                    run('spirv-opt', '--set-spec-const-default-value',
                        f'256:{int(mode)} 257:0.3 258:1', '--freeze-spec-const', '--fold-spec-const-op-composite', '-O',
                        str(module), '-o', str(specialized))
                    run('spirv-val', '--target-env', 'vulkan1.0', str(specialized))
                    opt = run('spirv-dis', str(specialized), stdout=subprocess.PIPE).stdout
                    assert ('OpKill' in opt) == mode
                    assert ('OpImageSampleImplicitLod' in opt) == mode
                    if mode:
                        assert re.search(r'OpCompositeExtract %float %\w+ 3\b', opt)
                        assert 'OpFOrdLessThan' in opt and 'OpFOrdGreaterThanEqual' not in opt
    print('PASS: embedded and rebuilt depth-only SPIR-V, entity MVP only, base UV -> alpha sample binding 2 -> strict below-mask discard')


if __name__ == '__main__':
    with TemporaryDirectory(prefix='vk-source-sun-masked-world-') as tmp:
        test_draw(Path(tmp))
        test_spirv(Path(tmp))
