#!/usr/bin/env python3
"""Focused test of GL's Source Water refraction fog selector (no assets/window)."""
import os
from pathlib import Path
import shlex
import subprocess
from tempfile import TemporaryDirectory


root = Path(__file__).resolve().parents[1]
source = (root / 'engine/gl/gl_rmain.c').read_text()
start = source.index('static qboolean GLR_RefractIntoAir(')
end = source.index('\n}\n', start) + 3
prelude = r'''
#include <assert.h>
#include <stddef.h>
#include <string.h>
typedef int qboolean;
typedef struct { float density; } fogstate_t;
typedef struct { qboolean sourcewaterfog; int recurse; fogstate_t globalfog; } refdef_t;
enum { SHADER_HASREFRACTDEPTH = 1, SHADER_HASPORTAL = 2, SHADER_HASRIPPLEMAP = 4 };
typedef struct { unsigned int flags; } shader_t;
typedef struct { int entity; } entity_t;
typedef struct { const shader_t *shader; const entity_t *ent; } batch_t;
typedef struct { float normal[3]; } plane_t;
static entity_t r_worldentity, door;
'''
checks = r'''
int main(void)
{
    refdef_t outer = {1, 0, {500}};
    shader_t shader = {SHADER_HASREFRACTDEPTH};
    batch_t batch = {&shader, &r_worldentity};
    plane_t out_of_water = {{0, 0, 1}}, into_water = {{0, 0, -1}}, wall = {{1, 0, 0}};
    assert(GLR_RefractIntoAir(&outer, &batch, 3, &out_of_water));
    assert(!GLR_RefractIntoAir(&outer, &batch, 3, &into_water));
    assert(!GLR_RefractIntoAir(&outer, &batch, 3, &wall));
    for (int portaltype = 0; portaltype <= 2; ++portaltype)
        assert(!GLR_RefractIntoAir(&outer, &batch, portaltype, &out_of_water));
    outer.sourcewaterfog = 0;
    assert(!GLR_RefractIntoAir(&outer, &batch, 3, &out_of_water));
    outer.sourcewaterfog = 1;
    outer.recurse = 1;
    assert(!GLR_RefractIntoAir(&outer, &batch, 3, &out_of_water));
    outer.recurse = 0;
    outer.globalfog.density = 0;
    assert(!GLR_RefractIntoAir(&outer, &batch, 3, &out_of_water));
    outer.globalfog.density = 500;
    batch.ent = &door;
    assert(!GLR_RefractIntoAir(&outer, &batch, 3, &out_of_water));
    batch.ent = &r_worldentity;
    shader.flags = 0; // reflective glass or depthless screen copy
    assert(!GLR_RefractIntoAir(&outer, &batch, 3, &out_of_water));
    shader.flags = SHADER_HASREFRACTDEPTH | SHADER_HASPORTAL;
    assert(!GLR_RefractIntoAir(&outer, &batch, 3, &out_of_water));
    shader.flags = SHADER_HASREFRACTDEPTH | SHADER_HASRIPPLEMAP;
    assert(!GLR_RefractIntoAir(&outer, &batch, 3, &out_of_water));
    shader.flags = SHADER_HASREFRACTDEPTH;
    plane_t slope = {{0.6f, 0, 0.8f}};
    assert(!GLR_RefractIntoAir(&outer, &batch, 3, &slope));
}
'''

with TemporaryDirectory(prefix='source-water-capture-fog-') as td:
    path = Path(td)
    case = path / 'test.c'
    exe = path / 'test'
    case.write_text(prelude + source[start:end] + checks)
    subprocess.run(shlex.split(os.environ.get('CC', 'cc')) +
                   ['-std=c99', '-Wall', '-Wextra', '-Werror', str(case), '-o', str(exe)], check=True)
    subprocess.run([exe], check=True)
print('Source Water refraction fog selection: PASS')
