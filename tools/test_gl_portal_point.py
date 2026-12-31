"""Compile the portal PVS point helper and exercise its actual in-place call pattern."""
import os
from pathlib import Path
import subprocess
import tempfile


source = (Path(__file__).resolve().parents[1] / 'engine/gl/gl_rmain.c').read_text()
start = source.index('static void R_PortalMeshPointToWorld(')
helper = source[start:source.index('\n}', start) + 2]
harness = r'''
#include <stdio.h>
typedef float vec3_t[3];
typedef struct { vec3_t origin, axis[3]; float scale; } entity_t;
static entity_t r_worldentity;
#define VectorCopy(s,d) do { (d)[0]=(s)[0]; (d)[1]=(s)[1]; (d)[2]=(s)[2]; } while (0)
''' + helper + r'''
static int check(const char *which, const entity_t *entity, const vec3_t expect)
{
    vec3_t point = {1, 2, 3}, result;
    int errors = 0;
    R_PortalMeshPointToWorld(entity, point, result);
    R_PortalMeshPointToWorld(entity, point, point);
    for (int i = 0; i < 3; ++i)
        if (result[i] != expect[i] || point[i] != expect[i]) {
            fprintf(stderr, "%s[%d]: expected %g, separate %g, in-place %g\n",
                    which, i, expect[i], result[i], point[i]);
            ++errors;
        }
    return errors;
}
int main(void)
{
    entity_t yaw = {{0}, {{0,1,0},{-1,0,0},{0,0,1}}, 1};
    entity_t tilted = {{10,20,30}, {{0,0,1},{1,0,0},{0,1,0}}, 2};
    entity_t unit = {{2,3,4}, {{1,0,0},{0,1,0},{0,0,1}}, 0};
    int errors = check("yaw", &yaw, (vec3_t){-2,1,3});
    errors += check("tilted", &tilted, (vec3_t){14,26,32});
    errors += check("unit", &unit, (vec3_t){3,5,7});
    errors += check("world", &r_worldentity, (vec3_t){1,2,3});
    errors += check("null", NULL, (vec3_t){1,2,3});
    return errors != 0;
}
'''
with tempfile.TemporaryDirectory(prefix='gl-portal-point-') as temp:
    exe = Path(temp) / 'test'
    subprocess.run([os.environ.get('CC','cc'), '-x', 'c', '-std=c99', '-O2', '-Wall', '-Werror',
                    '-o', str(exe), '-'], input=harness, text=True, check=True)
    subprocess.run([str(exe)], check=True)
print('Portal mesh point: 5 separate and in-place transforms passed')
