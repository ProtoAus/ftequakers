#!/usr/bin/env python3
"""Exercise the game client's present and acquire producer against a fake WSI.

CPATH=<Vulkan SDK include> python3 tools/test_vk_acquire.py
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

engine = Path(__file__).resolve().parents[1] / 'engine'
init = (engine / 'vk/vk_init.c').read_text()


def section(start, stop):
    i = init.index(start)
    return init[i:init.index(stop, i)]


fixture = r'''
#include "quakedef.h"
#include "vkrenderer.h"
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#undef vk
#define vk mock
static struct vulkaninfo_s mock;
#undef RSpeedMark
#undef RSpeedEnd
#define RSpeedMark() ((void)0)
#define RSpeedEnd(n) ((void)0)
#undef Con_Printf
#undef Con_DPrintf
#define Con_Printf(...) ((void)0)
#define Con_DPrintf(...) ((void)0)
#undef WAYLANDQUAKE
static double tick;
#define Sys_DoubleTime() (++tick)
static struct vkframe frame;
static struct vk_rendertarg images[4];
static VkResult next[8], present_result;
static unsigned int requests, presents, consume_during;
static uint64_t timeouts[8];
static VkResult present(const VkPresentInfoKHR *p)
{
    assert(p->sType == VK_STRUCTURE_TYPE_PRESENT_INFO_KHR && p->swapchainCount == 1);
    assert(p->waitSemaphoreCount == 1 && p->pWaitSemaphores == &frame.backbuf->presentsemaphore);
    assert(*p->pImageIndices == 2 && p->pSwapchains == &vk.swapchain);
    ++presents;
    return present_result;
}
static VkResult acquire(uint64_t ns, VkSemaphore sem, VkFence fence, unsigned int *index)
{
    const unsigned slot = vk.acquirelast % ACQUIRELIMIT;
    assert(requests < countof(next));
    assert(sem == vk.acquiresemaphores[slot] && fence == vk.acquirefences[slot]);
    assert((!!sem) != (!!fence));
    timeouts[requests] = ns;
    if (consume_during == requests+1) {
        assert(!ns && vk.acquirenext != vk.acquirelast);
        ++vk.acquirenext;
    }
    *index = (next[requests] == VK_SUCCESS || next[requests] == VK_SUBOPTIMAL_KHR) ? 3 : ~0u;
    return next[requests++];
}
#define vkQueuePresentKHR(q,p) present(p)
#define vkAcquireNextImageKHR(d,s,n,m,f,i) acquire(n,m,f,i)
''' + section('static unsigned int VK_AcquireRead(', 'qboolean VK_SCR_GrabBackBuffer(void)\n{') + section(
    'void VK_DoPresent(struct vkframe *theframe)\n{', 'static void VK_Submit_DoWork(void)\n{') + r'''
static void setup(void)
{
    memset(&vk, 0, sizeof(vk));
    memset(&frame, 0, sizeof(frame));
    memset(next, 0, sizeof(next));
    vk.backbufs = images;
    vk.backbuf_count = countof(images);
    vk.dopresent = VK_DoPresent;
    vk.acquirelast = vk.acquirenext = 5;
    vk.acquirelimit = vk.acquirecredits = 1;
    for (int i = 0; i < ACQUIRELIMIT; i++)
        vk.acquirefences[i] = (VkFence)(uintptr_t)(i+1);
    frame.backbuf = &images[2];
    frame.profileactive = true;
    requests = presents = consume_during = 0;
    present_result = VK_SUCCESS;
    tick = 0;
}
static void basic(void)
{
    setup();
    VK_DoPresent(NULL);
    assert(!requests && !presents);
    VK_DoPresent(&frame);
    assert(presents == 1 && requests == 1 && timeouts[0] == UINT64_MAX);
    assert(vk.acquirelast == 6 && vk.acquirenext == 5 && vk.acquirebufferidx[5] == 3);
    assert(!vk.neednewswapchain && !vk.devicelost);
    struct vk_acquire_source s = vk.acquiresource[5];
    assert(s.serial == 5 && s.credits == 1 && !s.misses && s.blocking);
    assert(s.present < s.presented && s.presented <= s.request && s.request < s.returned);
    setup();
    frame.profileactive = false;
    vk.acquiresource[5].returned = 10;
    vk.acquirenext--;
    vk.acquirefences[5] = VK_NULL_HANDLE;
    vk.acquiresemaphores[5] = (VkSemaphore)(uintptr_t)1;
    VK_DoPresent(&frame);
    assert(!tick && !vk.acquiresource[5].returned && !timeouts[0] && vk.acquirelast == 6);
    setup();
    next[0] = VK_SUBOPTIMAL_KHR;
    VK_DoPresent(&frame);
    assert(vk.acquirelast == 6 && vk.neednewswapchain && !vk.devicelost);
    const VkResult lost[] = {VK_ERROR_OUT_OF_DATE_KHR, VK_ERROR_SURFACE_LOST_KHR, VK_ERROR_DEVICE_LOST,
                             VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_OUT_OF_HOST_MEMORY};
    for (unsigned int i = 0; i < countof(lost); i++) {
        setup();
        next[0] = lost[i];
        VK_DoPresent(&frame);
        assert(vk.neednewswapchain && vk.acquirelast == 5 && requests == 1);
        assert(!!vk.devicelost == (i != 0));
        setup();
        present_result = lost[i];
        VK_DoPresent(&frame);
        assert(vk.neednewswapchain && !requests && vk.acquirelast == 5);
    }
    for (int i = 0; i < 2; i++) {
        setup();
        next[0] = i ? VK_TIMEOUT : VK_NOT_READY;
        VK_DoPresent(&frame);
        assert(vk.neednewswapchain && vk.acquirelast == 5 && !vk.devicelost);
        setup();
        vk.acquirenext--;
        vk.acquirecredits = 2;
        next[0] = i ? VK_TIMEOUT : VK_NOT_READY;
        VK_DoPresent(&frame);
        assert(!vk.neednewswapchain && vk.acquirelast == 5 && vk.acquiremisses == 1);
        assert(vk.acquirecredits == 1 && !timeouts[0]);
    }
}
static void policy(void)
{
    setup();
    for (int mode = 0; mode <= 2; ++mode)
        assert(!VK_AcquirePolicy(false, mode, 0.010));
    assert(VK_AcquirePolicy(true, 1, 0.000499) == 1);
    assert(VK_AcquirePolicy(true, 1, 0.0005) == 2);
    for (int n = 0; n < 15; ++n)
        assert(VK_AcquirePolicy(true, 1, 0) == 2);
    assert(VK_AcquirePolicy(true, 1, 0) == 1 && !vk.acquireburst);
    assert(VK_AcquirePolicy(true, 1, 0.002) == 2);
    assert(VK_AcquirePolicy(true, 0, 0.010) == 1 && !vk.acquireburst);
    assert(VK_AcquirePolicy(true, 2, 0) == 2);
    // Default policy protects a raced poll without a spare even after a stall.
    vk.acquirelimit = vk.acquirecredits = 2;
    vk.acquirenext--;
    consume_during = 1;
    frame.refill = VK_AcquirePolicy(true, 0, 0.025);
    next[0] = VK_NOT_READY;
    VK_DoPresent(&frame);
    assert(!vk.neednewswapchain && vk.acquirecredits == 1 && requests == 1);
    VK_DoPresent(&frame);
    assert(!vk.neednewswapchain && vk.acquirecredits == 1 && requests == 2);
}
static void recovery(void)
{
    // The consumer can take the last ready image while WSI is checking
    // for another one. It now owns the next present; a rebuild is incorrect.
    for (int i = 0; i < 2; ++i) {
        setup();
        frame.refill = 2;
        vk.acquirelimit = vk.acquirecredits = 2;
        vk.acquirenext--;
        consume_during = 1;
        next[0] = i ? VK_TIMEOUT : VK_NOT_READY;
        VK_DoPresent(&frame);
        assert(vk.acquirelast == vk.acquirenext && !vk.neednewswapchain);
        assert(vk.acquirecredits == 1 && vk.acquiremisses == 1);
        assert(!vk.acquiresource[5].returned && !vk.acquirerefilled);
        // The outstanding frame subsequently presents. Take its replacement
        // before the optional spare returns; a spare miss must not reset either.
        consume_during = 3;
        next[2] = next[0];
        VK_DoPresent(&frame);
        assert(vk.acquirelast == vk.acquirenext && !vk.neednewswapchain);
        assert(vk.acquirecredits == 1 && vk.acquiremisses == 2);
        assert(vk.acquiresource[5].returned && !vk.acquiresource[6].returned);
        VK_DoPresent(&frame);
        assert(!vk.neednewswapchain && vk.acquirelast == 8 && vk.acquirecredits == 2);
        assert(vk.acquirerefilled == 1 && vk.acquirebufferidx[6] == 3);
        setup();
        frame.refill = true;
        next[0] = i ? VK_TIMEOUT : VK_NOT_READY;
        VK_DoPresent(&frame);
        assert(vk.neednewswapchain && !vk.acquirecredits && requests == 1);
    }
    // Already-authorized work can finish during teardown. The worker must
    // not sample or clear the main thread's restart flag to decide to refill.
    setup();
    vk.acquirelimit = 2;
    frame.refill = 2;
    vk.neednewswapchain = true;
    VK_DoPresent(&frame);
    assert(vk.neednewswapchain && vk.acquirelast == 7 && !timeouts[1]);
    // A successful present at reduced depth replaces itself and may request
    // at most one extra image. Never block, reset or republish on a spare miss.
    setup();
    vk.acquirelimit = 2;
    frame.refill = 2;
    VK_DoPresent(&frame);
    assert(presents == 1 && requests == 2 && timeouts[0] == UINT64_MAX && !timeouts[1]);
    assert(vk.acquirecredits == 2 && vk.acquirelast == 7 && vk.acquirerefilled == 1);
    assert(vk.acquiresource[5].credits == 1 && vk.acquiresource[6].credits == 2);
    assert(vk.acquiresource[5].returned < vk.acquiresource[6].returned);
    assert(vk.acquiresource[6].serial == 6 && !vk.acquiresource[6].blocking);
    // Both frames consumed (one still queued). Empty ring does NOT mean the
    // swapchain can support another prefetched image.
    vk.acquirenext = vk.acquirelast;
    VK_DoPresent(&frame);
    assert(requests == 3 && vk.acquirecredits == 2 && vk.acquirelast == 8);
    for (int i = 0; i < 2; i++) {
        setup();
        vk.acquirelimit = 2;
        frame.refill = 2;
        next[1] = i ? VK_TIMEOUT : VK_NOT_READY;
        VK_DoPresent(&frame);
        assert(!vk.neednewswapchain && !timeouts[1] && requests == 2);
        assert(vk.acquirelast == 6 && vk.acquirecredits == 1 && vk.acquiremisses == 1);
        assert(!vk.acquiresource[6].returned && !vk.acquirerefilled);
        ++vk.acquirenext;
        VK_DoPresent(&frame);
        assert(vk.acquirelast == 8 && vk.acquirecredits == 2 && vk.acquirerefilled == 1);
        assert(vk.acquirebufferidx[6] == 3 && vk.acquiresource[6].misses == 1);
    }
    setup();
    vk.acquirelimit = 2;
    VK_DoPresent(&frame);
    assert(requests == 1 && vk.acquirecredits == 1); // disabled at submit
    setup();
    frame.refill = 2;
    vk.acquirelimit = 3;
    next[1] = VK_SUBOPTIMAL_KHR;
    VK_DoPresent(&frame);
    assert(vk.neednewswapchain && vk.acquirelast == 7 && requests == 2);
    setup();
    frame.refill = 2;
    vk.acquirelimit = 2;
    next[1] = VK_ERROR_OUT_OF_DATE_KHR;
    VK_DoPresent(&frame);
    assert(vk.neednewswapchain && vk.acquirelast == 6 && requests == 2);
}
// Single producer and consumer, packed slots, deliberately cross UINT_MAX.
enum { N = 100000 };
static void *writer(void *unused)
{
    for (unsigned i = 1; i <= N; i++) {
        unsigned seq = vk.acquirelast;
        while (seq - VK_AcquireRead(&vk.acquirenext) >= ACQUIRELIMIT-1) ;
        unsigned slot = seq % ACQUIRELIMIT;
        vk.acquirebufferidx[slot] = i % 4;
        vk.acquiresource[slot].serial = seq;
        vk.acquiresource[slot].returned = i;
        VK_AcquireAdvance(&vk.acquirelast);
    }
    return NULL;
}
static void wrapped(void)
{
    pthread_t thread;
    setup();
    vk.acquirenext = vk.acquirelast = UINT_MAX - 6;
    assert(!pthread_create(&thread, NULL, writer, NULL));
    for (unsigned i = 1; i <= N; i++) {
        unsigned seq = vk.acquirenext;
        while (seq == VK_AcquireRead(&vk.acquirelast)) ;
        unsigned slot = seq % ACQUIRELIMIT;
        assert(vk.acquirebufferidx[slot] == i % 4);
        assert(vk.acquiresource[slot].serial == seq && vk.acquiresource[slot].returned == i);
        VK_AcquireAdvance(&vk.acquirenext);
    }
    assert(!pthread_join(thread, NULL) && vk.acquirelast == vk.acquirenext);
}
int main(void)
{
    basic();
    policy();
    recovery();
    wrapped();
    puts("PASS: WSI handoff, failure paths, profiling and 100000 threaded publications across wrap");
}
'''

if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'acquire'
        includes = ['-I' + str(engine / sub) for sub in ('client', 'common', 'gl', 'server', 'vk', 'qclib', 'd3d')]
        subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-O2', '-DVKQUAKE', '-DMULTITHREAD',
                        '-DCONFIG_FILE_NAME=config_fteqw.h', '-Wall', '-Werror', '-Wno-missing-field-initializers',
                        *includes, '-x', 'c', '-', '-o', exe, '-lm', '-pthread'], input=fixture, text=True, check=True)
        subprocess.run([exe], check=True, timeout=20)
