#!/usr/bin/env python3
"""Exercise exact detail script selection (stub VMT reads) and GLSL compilation.

Run: python tools/test_detail_opacity.py [--validator glslangValidator]
Optional --plugin verifies the generated detail shader bytes in a built plugin.
This does not replace native pixel, asset-provider, or visibility tests.
"""
import argparse
import ast
import os
from pathlib import Path
import shlex
import subprocess
from tempfile import TemporaryDirectory

root = Path(__file__).resolve().parents[1] / 'plugins/hl2'
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--cc', default=os.environ.get('CC', 'cc'))
p.add_argument('--validator', default='glslangValidator')
p.add_argument('--plugin', type=Path)
a = p.parse_args()
c = (root / 'mat_vmt.c').read_text()
script = c[c.index('static qboolean Mat_VMT_DetailScript('):c.index('static qboolean Shader_LoadVMT(', c.index('static qboolean Mat_VMT_DetailScript('))]
shader = (root / 'glsl/vmt/detail.glsl').read_text()
header = (root / 'mat_vmt_progs.h').read_text()
embed = header.split('"vmt/detail",\n', 1)[1].split('\n},', 1)[0]
embedded_source = ''.join(ast.literal_eval(line) for line in embed.splitlines() if line.startswith('"'))
if a.plugin and embedded_source.encode() not in a.plugin.read_bytes():
    raise SystemExit('Generated detail shader missing from plugin')

stub = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int qboolean;
#define false 0
#define Q_snprintfz snprintf
typedef struct {
    int alphatest, translucent_vmt, additive;
    float alphatestref;
    struct { char name[64]; } tex[1];
    char *sourcefile;
} vmtstate_t;
static struct { void *(*Malloc)(size_t); void (*Free)(void *); } plug = {malloc, free}, *plugfuncs = &plug;
static vmtstate_t fixture;
static qboolean loaded;
static qboolean VMT_ReadVMT(const char *name, vmtstate_t *out) {
    assert(!strcmp(name, "detail/detailsprites"));
    *out = fixture;
    return loaded;
}
'''
checks = r'''
static void check(int t, int m, int add, float threshold, const char *options) {
    char out[4096], needle[128];
    fixture = (vmtstate_t){m, t, add, threshold, {{"detail/detailsprites"}}, NULL};
    assert(Mat_VMT_DetailScript("1400/350/detail/detailsprites", out, sizeof(out)));
    snprintf(needle, sizeof(needle), "\"vmt/detail#MAXD=1400#FADE=350%s\"", options);
    assert(strstr(out, needle));
    assert(strstr(out, "diffusemap \"materials/detail/detailsprites.vtf\""));
    assert(strstr(out, "surfaceparm noshadows"));
    assert(!strstr(out, "blendfunc"));
}
int main(void) {
    char out[4096];
    assert(!Mat_VMT_DetailScript("1400/350/detail/detailsprites", out, sizeof(out)));
    loaded = 1;
    assert(!Mat_VMT_DetailScript("0/350/detail/detailsprites", out, sizeof(out)));
    assert(!Mat_VMT_DetailScript("1400/350", out, sizeof(out)));
    check(0,0,0,0,"");
    check(1,0,0,0,"#TEXOPACITY");
    check(0,1,0,0,"#MASK=0.500000");
    check(0,1,0,0.7f,"#MASK=0.700000");
    check(1,1,0,0.4f,"#TEXOPACITY#MASK=0.400000");
    check(1,0,1,0,"");
}
'''
# Compile standalone GL 1.10 with minimal engine declarations. The native
# fixture tests the real load, view uniforms, texture sampling and coverage.
standalone = lambda text: '\n'.join(line if not line.startswith('#include') else '' for line in text.splitlines() if not line.startswith('!!'))
common = '''
vec4 fog4(vec4 c) { return c; }
uniform vec3 e_eyepos;
uniform float e_alphacoverage;
uniform mat4 m_modelviewprojection;
uniform sampler2D s_diffuse;
'''
with TemporaryDirectory(prefix='detail-opacity-') as directory:
    d = Path(directory)
    src = d / 'fixture.c'
    exe = d / 'fixture'
    src.write_text(stub + script + checks)
    subprocess.run([*shlex.split(a.cc), '-std=c99', '-Wall', '-Wextra', '-Werror', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    for text in (shader, embedded_source):
        for stage in ('vert', 'frag'):
            stage_define = '#define VERTEX_SHADER\nattribute vec4 v_position, v_colour;\nattribute vec3 v_normal;\nattribute vec2 v_texcoord;\n' if stage == 'vert' else '#define FRAGMENT_SHADER\n'
            for mode in ('', '#define TEXOPACITY\n', '#define MASK 0.7\n', '#define TEXOPACITY\n#define MASK 0.4\n'):
                for a2c in ('', '#define FTE_ALPHACOVERAGE\n'):
                    glsl = d / ('detail.' + stage)
                    glsl.write_text('#version 110\n' + stage_define + mode + a2c + common + standalone(text))
                    subprocess.run([a.validator, str(glsl)], check=True)
print('PASS: detail material options, distance arguments, no shadow casting, and 32 GLSL stage compilations')
