#!/usr/bin/env python3
"""Compile the GL automatic-uniform loop against driver lookup variants."""
import os
import re
from pathlib import Path
import subprocess
import tempfile


gl = Path(__file__).resolve().parents[1] / 'engine/gl'
# Both driver spellings are essential, and the fast path only looks back one entry.
table = (gl / 'gl_shader.c').read_text().split('shader_unif_names[]', 1)[1].split('};', 1)[0]
rows = re.findall(r'\{\s*"([^"]+)"\s*,\s*(SP_\w+)\s*\}', table)
for name, kind in [('l_fakeshadowmatrix', 'SP_FAKESHADOWMATRIX'),
                   ('l_fakeshadowcell', 'SP_FAKESHADOWCELL'),
                   ('l_fakeshadowworld', 'SP_FAKESHADOWWORLD'),
                   ('l_fakeshadowinfo', 'SP_FAKESHADOWINFO'),
                   ('e_light_ambientcube', 'SP_E_L_AMBIENTCUBE'),
                   ('e_srclight', 'SP_E_SRCLIGHT')]:
    i = rows.index((name + '[0]', kind))
    assert rows[i + 1] == (name, kind), name

source = (gl / 'gl_vidcommon.c').read_text()
start = source.index('for (i = 0; shader_unif_names[i].name; i++)',
                     source.index('static void GLSlang_ProgAutoFields('))
loop = source[start:source.index('/*set cvar uniforms*/', start)]
program = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#define BZ_Realloc realloc
struct parm { int type; unsigned handle; void *pval; };
struct program {
    struct { struct { unsigned handle; } glsl; } h;
    unsigned numparms;
    struct parm *parm;
};
static struct { const char *name; int ptype; } shader_unif_names[] = {
    {"shadow[0]", 1}, {"shadow", 1}, {"other", 2}, {NULL, 0}
};
static int location[3], queried;
static int qglGetUniformLocationARB(unsigned prog, const char *name) {
    assert(prog == 42 && queried < 3 && shader_unif_names[queried].name == name);
    return location[queried++];
}
static void collect(struct program *pp) {
    unsigned i, maxparms = 0;
    int uniformloc;
''' + loop + r'''
}
int main(void) {
    struct program p = {0};
    p.h.glsl.handle = 42;
    for (int a = -1; a <= 1; a++)
    for (int b = -1; b <= 1; b++)
    for (int c = -1; c <= 1; c++) {
        location[0] = a; location[1] = b; location[2] = c;
        queried = 0;
        collect(&p);
        assert(queried == 3);
        unsigned n = 0;
        for (int i = 0; i < 3; i++) {
            if (location[i] < 0 || (i == 1 && a == b)) continue;
            assert(n < p.numparms && !p.parm[n].pval);
            assert(p.parm[n].handle == (unsigned)location[i]);
            assert(p.parm[n].type == (i == 2 ? 2 : 1));
            n++;
        }
        assert(n == p.numparms);
        free(p.parm); p.parm = NULL; p.numparms = 0;
    }
    puts("PASS GL uniform aliases: 27 missing, zero, equal, distinct and mixed-type cases");
}
'''
with tempfile.TemporaryDirectory(prefix='gl-uniforms-') as tmp:
    exe = Path(tmp) / 'probe'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c99', '-Wall', '-Werror',
                    '-x', 'c', '-', '-o', exe], input=program, text=True, check=True)
    subprocess.run([exe], check=True)
