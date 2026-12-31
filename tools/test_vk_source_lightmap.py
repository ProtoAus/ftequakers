#!/usr/bin/env python3
"""Exercise the Vulkan environment state across worlds, frames and absent plugins."""
from pathlib import Path
import subprocess
import tempfile

engine = Path(__file__).resolve().parents[1] / 'engine'
source = (engine / 'vk/vk_backend.c').read_text()
start = source.index('static float VKBE_SourceEnvScale(void)')
function = source[start:source.index('\n}', start) + 2]
vulkan = engine / 'shaders/vulkan'
for shader, uv in [('lightmapped', 'lmtc'), ('transition', 'lm')]:
    text = (vulkan / f'vmt/{shader}.glsl').read_text()
    view = text.index(f'col.rgb = SourceLightmapView({uv});')
    assert text.index('SourceCutoutCoverage(') < text.index('SourceBakedLight(') < view
    if shader == 'lightmapped':
        assert text.index('col.a = coverage;') < text.index('SourceLinearBlend(') < text.index('fog3(') < view
    else:
        assert view < text.index('fog4(') < text.index('col.a = coverage;')
    assert '!!argb envdefault=false' in text
view = (vulkan / 'sys/source_baked_light.h').read_text().split('vec3 SourceLightmapView(', 1)[1].split('\n}', 1)[0]
assert 'texelFetch(s_lightmap, at, 0)' in view and 'texture2D(s_lightmap, uv)' in view
assert 'SourceLightmapTexel(' not in view  # no bicubic reconstruction in either debug view
for path in ['sys/source_world_env.h', 'vmt/vertexlit.glsl']:
    text = (vulkan / path).read_text()
    assert text.index('arg_envdefault ? source_envscale : 1.0') < text.index('spec = surf_cube_colour(cube * mask, tint, TINT_ENVCONTRAST, TINT_ENVSAT);')
colour = (vulkan / 'sys/surf_surfaces.h').read_text().split('vec3 surf_cube_colour(', 1)[1].split('\n}', 1)[0]
assert colour.index('cube * tint') < colour.index('mix(c, c * c') < colour.index('SURF_LUMA')  # tint, contrast, saturation

fixture = r'''
#include <assert.h>
#include <string.h>
#define MDLF_SOURCEBSP 4
#define bound(minimum, x, maximum) ((x)<(minimum)?(minimum):((x)>(maximum)?(maximum):(x)))
typedef struct { unsigned int engineflags; } model_t;
typedef struct { float value; } cvar_t;
static cvar_t missing, strength;
static struct { model_t *model; } r_worldentity;
static int host_framecount, absent, calls;
static cvar_t *Cvar_FindVar(const char *name) {
    calls++;
    if (!strcmp(name,"hl2_cubemaps_unbuilt")) return absent==1 ? NULL : &missing;
    assert(!strcmp(name,"hl2_envmap_unbuilt"));
    return absent==2 ? NULL : &strength;
}
''' + function + r'''
int main(void) {
    model_t source={MDLF_SOURCEBSP}, other={MDLF_SOURCEBSP}, regular={0};
    assert(VKBE_SourceEnvScale()==1 && !calls);
    r_worldentity.model=&regular;
    assert(VKBE_SourceEnvScale()==1 && !calls);
    r_worldentity.model=&source;
    missing.value=1; strength.value=.25f;
    for(int i=0;i<500;i++) assert(VKBE_SourceEnvScale()==.25f);
    assert(calls==2);
    missing.value=0; r_worldentity.model=&other;
    assert(VKBE_SourceEnvScale()==1 && calls==4);
    missing.value=1; strength.value=5; host_framecount++;
    assert(VKBE_SourceEnvScale()==1);
    strength.value=-1; host_framecount++;
    assert(VKBE_SourceEnvScale()==0);
    for(absent=1;absent<=2;absent++) { host_framecount++; assert(VKBE_SourceEnvScale()==1); }
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'scale'
    subprocess.run(['cc', '-std=c99', '-Wall', '-Werror', '-x', 'c', '-', '-o', exe], input=fixture, text=True, check=True)
    subprocess.run([exe], check=True)
print('PASS: lightmap cutout order, reflection tint, frame reuse, map change, limits and plugin fallback')
