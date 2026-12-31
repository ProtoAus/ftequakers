#!/usr/bin/env python3
"""P2667: run the actual renderer queue with a recording draw callback and no GPU."""
from pathlib import Path
import os
import subprocess
import tempfile


CLIENT = Path(__file__).resolve().parents[1] / 'engine' / 'client'
STUBS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
typedef bool qboolean;
#define Z_Malloc(n) calloc(1,n)
#define Z_Free free
#define DotProduct(a,b) ((a)[0]*(b)[0])
static float vpn[3]={1,0,0};
static struct {float vieworg[3];} r_refdef;
'''
TEST = r'''
static int id[800], seen, batches;
static void record(int n, void **obj, void *type)
{
    assert(n > 0 && n <= 512);
    ++batches;
    for (int i = 0; i < n; i++) {
        int depth = *(int *)obj[i];
        assert(type == &id[depth < 50]);
        assert(depth == 799-seen);
        ++seen;
    }
}
int main(void)
{
    RQ_Init();
    RQ_BeginFrame();
    // Scramble submission; the first type spans two batches, the other one.
    for (int i = 0; i < 800; i++) {
        int d = i*7 % 800;
        float pos[] = {d+1,0,0};
        id[d] = d;
        RQ_AddDistReorder(record, &id[d], &id[d < 50], pos);
    }
    RQ_RenderBatch();
    assert(seen == 800 && batches == 3);
    seen = 0;
    RQ_RenderBatchClear();
    assert(seen == 800 && batches == 6);
    seen = 0;
    RQ_RenderBatch();
    assert(!seen);
    RQ_Shutdown();
}
'''

if __name__ == '__main__':
    source = (CLIENT / 'renderque.c').read_text().replace('#include "quakedef.h"', STUBS)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test-queue'
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-I', CLIENT, '-x', 'c', '-', '-o', exe],
                       input=source + TEST, text=True, check=True)
        subprocess.run([exe], check=True)
    print('render queue: both passes far to near across type and batch boundaries')
