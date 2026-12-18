#!/usr/bin/env python3
"""Exercise the actual upload-fence checkout, submission and completion paths with a fake device.

CPATH=<Vulkan SDK include> python3 tools/test_vk_upload_fences.py
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

engine = Path(__file__).resolve().parents[1] / 'engine'
source = (engine / 'vk/vk_init.c').read_text()


def section(start, end):
    pos = source.index(start)
    return source[pos:source.index(end, pos)]


fixture = r'''
#include "quakedef.h"
#include "vkrenderer.h"
#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>
#undef vk
#define vk mock_device
static struct vulkaninfo_s mock_device;
#undef Z_Free
#define Z_Free(ptr) free(ptr)
#define Sys_LockConditional(c) ((void)0)
#define Sys_UnlockConditional(c) ((void)0)
#define vkEndCommandBuffer(c) assert(c)
#define vkFreeCommandBuffers(d,p,n,c) assert((n)==1 && *(c))
static jmp_buf fatal;
#define Sys_Error(...) longjmp(fatal,1)
static int fail, created, destroyed, resets, passed;
struct fake { int ready, busy; };
static struct fake *state(VkFence f) { assert(f); return (struct fake *)f; }
static VkResult create(const VkFenceCreateInfo *info,VkFence *out) {
    assert(info->sType==VK_STRUCTURE_TYPE_FENCE_CREATE_INFO && !info->flags && !info->pNext);
    if(fail==1) { *out=(VkFence)1; return VK_ERROR_OUT_OF_HOST_MEMORY; }
    *out=(VkFence)calloc(1,sizeof(struct fake)); ++created; return VK_SUCCESS;
}
static VkResult reset(VkFence f) {
    struct fake *s=state(f); assert(s->ready && !s->busy);
    if(fail==2) return VK_ERROR_DEVICE_LOST;
    s->ready=0; ++resets; return VK_SUCCESS;
}
static void destroy(VkFence f) { assert(!state(f)->busy); free(state(f)); ++destroyed; }
#define vkCreateFence(d,i,a,o) create(i,o)
#define vkDestroyFence(d,f,a) destroy(f)
#define vkResetFences(d,n,f) (assert((n)==1),reset(*(f)))
#define vkGetFenceStatus(d,f) (state(f)->ready ? VK_SUCCESS : VK_NOT_READY)
static void submit(struct vk_fencework *w) {
    struct fake *s=state(w->fence); assert(!s->ready && !s->busy); s->busy=1;
    if (vk.fencework_last) vk.fencework_last->next=w;
    else vk.fencework=w;
    vk.fencework_last=w;
}
#define VK_Submit_Work(c,a,b,s,f,p,w) submit(w)
''' + section('static VkFence vk_idleuploadfences[', '//allocate and begin a commandbuffer') + section(
    'void VK_FencedSubmit(void *work)', 'void VK_FencedSync(void *work)') + r'''
static void done(void *arg) {
    struct vk_fencework *w=arg;
    assert(state(w->fence)->ready && !state(w->fence)->busy);
    for(unsigned i=0;i<vk_numidleuploadfences;i++) assert(vk_idleuploadfences[i]!=w->fence);
    ++passed;
}
static VkFence borrowed;
static void presented(void *arg) {
    struct vk_fencework *w=arg; assert(!w->cbuf && w->fence==borrowed);
    w->fence=VK_NULL_HANDLE;
}
static VkFence send(void) {
    struct vk_fencework *w=calloc(1,sizeof(*w));
    w->Passed=done; w->cbuf=(VkCommandBuffer)w; VK_FencedSubmit(w); return w->fence;
}
static void signal_fence(VkFence f) {
    struct fake *s=state(f); assert(s->busy && !s->ready); s->busy=0; s->ready=1;
}
int main(void) {
    enum { N = countof(vk_idleuploadfences) + 3 };
    VkFence f[N];
    for(int i=0;i<N;i++) f[i]=send();
    assert(created==N && !passed && !resets);
    for(int i=1;i<N;i++) signal_fence(f[i]);
    VK_FencedCheck(); assert(!vk_numidleuploadfences && !passed);
    signal_fence(f[0]); VK_FencedCheck();
    assert(passed==N && destroyed==3 && vk_numidleuploadfences==N-3);
    struct vk_fencework *w=calloc(1,sizeof(*w));
    borrowed=w->fence=(VkFence)calloc(1,sizeof(struct fake)); w->Passed=presented;
    submit(w); signal_fence(borrowed); VK_FencedCheck();
    assert(state(borrowed)->ready && !vk.fencework && !vk.fencework_last && destroyed==3);
    free(state(borrowed));
    for(int i=0;i<10000;i++) {
        VkFence current=send(); assert(!state(current)->ready);
        signal_fence(current);
    }
    VK_FencedCheck(); assert(created==N && resets==10000 && passed==N+10000);
    VK_FreeUploadFences(); VK_FreeUploadFences();
    assert(!vk_numidleuploadfences && destroyed==created);
    fail=1;
    if(!setjmp(fatal)) { (void)VK_TakeUploadFence(); abort(); }
    fail=0; borrowed=send(); signal_fence(borrowed); VK_FencedCheck();
    fail=2;
    if(!setjmp(fatal)) { (void)VK_TakeUploadFence(); abort(); }
    assert(!vk_numidleuploadfences && !vk.fencework); destroy(borrowed);
    assert(created==destroyed);
    puts("PASS: delayed and out-of-order completions, overflow, frame ownership, 10000 resets, shutdown and driver errors");
    return 0;
}
'''

if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'upload-fences'
        includes = ['-I' + str(engine / sub) for sub in ('client', 'common', 'gl', 'server', 'vk', 'qclib', 'd3d')]
        subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-DVKQUAKE', '-DMULTITHREAD',
                        '-DCONFIG_FILE_NAME=config_fteqw.h', '-Wall', '-Werror', '-Wno-missing-field-initializers',
                        *includes, '-x', 'c', '-', '-o', exe, '-lm'], input=fixture, text=True, check=True)
        subprocess.run([exe], check=True)
