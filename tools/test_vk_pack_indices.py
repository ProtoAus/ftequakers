#!/usr/bin/env python3
"""Check Vulkan packed indices against scalar rebasing, including 16-bit wrap.

Run with CC='clang -fsanitize=address,undefined' to check both buffer ends.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'engine/vk/vk_backend.c').read_text()
start = source.index('static void BE_PackWorldIndices(')
packer = source[start:source.index('\n}', start) + 2]
fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif
#if sizeof_index_t == 2
typedef uint16_t index_t;
#else
typedef uint32_t index_t;
#endif
typedef struct { int numindexes; unsigned int vbofirstvert; index_t *indexes; } mesh_t;
'''
check = r'''
int main(void)
{
    // Mesh pointers repeat and are intentionally not in storage order.
    static const unsigned order[] = {2, 0, 4, 1, 0, 3, 2};
    static const unsigned counts[] = {0, 3, 6, 384, 1536};
    static const unsigned bases[] = {0, 32767, 32768, 65535, 0x1fffe};
    unsigned i, j, len, align, tests = 0;
    for (len = 0; len < 49; ++len)
    for (align = 0; align < 64; ++align)
    {
        mesh_t models[5], *list[7];
        index_t *raw[5], *actual, *expected;
        unsigned used = 0, prefix = 8 + align / 8;
        for (i = 0; i < 5; ++i)
        {
            unsigned offset = (align + i) % 8, count = i ? counts[i] : len;
            // No spare capacity after the source, including the short tail.
            raw[i] = malloc((offset + count + 1) * sizeof(index_t));
            assert(raw[i]);
            models[i].indexes = raw[i] + offset + 1;
            models[i].numindexes = count;
            models[i].vbofirstvert = bases[(i + len) % 5];
            for (j = 0; j < count; ++j)
                models[i].indexes[j] = (index_t)(j * 31337u + len + 65530u);
        }
        for (i = 0; i < 7; ++i)
        {
            list[i] = &models[order[i]];
            used += list[i]->numindexes;
        }
        actual = malloc((prefix + used) * sizeof(index_t));
        expected = malloc((prefix + used) * sizeof(index_t));
        assert(actual && expected);
        memset(actual, 0xab, (prefix + used) * sizeof(index_t));
        memset(expected, 0xab, prefix * sizeof(index_t));
        used = prefix;
        for (i = 0; i < 7; ++i)
            for (j = 0; j < (unsigned)list[i]->numindexes; ++j)
                expected[used++] = (index_t)(list[i]->indexes[j] + list[i]->vbofirstvert);
        BE_PackWorldIndices(actual + prefix, list, 0);
        BE_PackWorldIndices(actual + prefix, list, 7);
        assert(!memcmp(expected, actual, used * sizeof(index_t)));
        ++tests;
        free(actual); free(expected);
        for (i = 0; i < 5; ++i) free(raw[i]);
    }
    printf("PASS: %u shuffled lists with %zu-bit indices\n", tests, 8*sizeof(index_t));
    return 0;
}
'''
if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'pack'
        for width in [2, 4]:
            subprocess.run([*shlex.split(os.getenv('CC', 'cc')), '-std=c99', '-Wall', '-Wextra', '-Werror',
                            '-Os', '-Dsizeof_index_t=' + str(width), '-x', 'c', '-', '-o', exe],
                           input=fixture + packer + check, text=True, check=True)
            subprocess.run([exe], check=True)
