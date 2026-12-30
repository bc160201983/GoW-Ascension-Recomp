/*
 * ps3recomp - the Vulkan renderer as rsx_live_draw.c sees it. See rsx_vk_live.h.
 *
 * Starts and stops the parts and runs the start-up tests. The game's drawing and
 * its flips go through the stand-ins of rsx_vk_dx.h, which take the parts here.
 */
#include "rsx_vk_live.h"
#include "rsx_vk_bind.h"
#include "rsx_vk_cmd.h"
#include "rsx_vk_dx_int.h"
#include "rsx_vk_memory.h"
#include "rsx_vk_pipeline.h"
#include "rsx_vk_shader.h"
#include "rsx_vk_swapchain.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_LOG(...) fprintf(stderr, "[vulkan] " __VA_ARGS__)

static struct {
    SRWLOCK            lock;        /* zero is SRWLOCK_INIT */
    int                up;
    rsx_vk_device      device;
    rsx_vk_memory      memory;
    rsx_vk_bind        bind;
    rsx_vk_pipelines   pipes;
    rsx_vk_swapchain   swap;
} s_live;

/* The lock is held. Safe on parts that were never made. */
static void live_release(void)
{
    if (s_live.device.device)
        s_live.device.fn.vkDeviceWaitIdle(s_live.device.device);
    rsx_vk_swapchain_shutdown(&s_live.swap);
    rsx_vk_pipelines_shutdown(&s_live.pipes);
    rsx_vk_bind_shutdown(&s_live.bind);
    rsx_vk_memory_shutdown(&s_live.memory);
    rsx_vk_device_shutdown(&s_live.device);
}

int rsx_vk_live_parts(rsx_vk_device** vk, rsx_vk_memory** mem, rsx_vk_bind** bind,
                      rsx_vk_pipelines** pipes, rsx_vk_swapchain** swap)
{
    if (!s_live.up)
        return -1;
    *vk = &s_live.device;
    *mem = &s_live.memory;
    *bind = &s_live.bind;
    *pipes = &s_live.pipes;
    *swap = &s_live.swap;
    return 0;
}

void rsx_vk_live_cache_dir(const char* dir)
{
    rsx_vk_pipelines_cache_dir(dir);
}

int rsx_vk_live_start(void* hwnd)
{
    const char* v = getenv("PS3_VSYNC");
    int rc = -1;
    AcquireSRWLockExclusive(&s_live.lock);
    if (s_live.up) {
        rc = 0;
    } else if (rsx_vk_device_init(&s_live.device, hwnd) == 0) {
        const char* why = NULL;
        if (rsx_vk_memory_init(&s_live.memory, &s_live.device))
            why = "no memory allocator";
        else if (s_live.device.validation && rsx_vk_memory_test(&s_live.memory))
            why = "the memory test failed";
        else if (s_live.device.validation && rsx_vk_texture_test(&s_live.memory))
            why = "the texture test failed";
        else if (rsx_vk_bind_init(&s_live.bind, &s_live.memory))
            why = "no descriptor binding system";
        else if (s_live.device.validation && rsx_vk_bind_test(&s_live.bind))
            why = "the binding test failed";
        else if (rsx_vk_pipelines_init(&s_live.pipes, &s_live.bind))
            why = "no pipeline system";
        else if (rsx_vk_swapchain_init(&s_live.swap, &s_live.device, hwnd, !(v && *v == '0')))
            why = "no swap chain for the game window";
        if (!why) {
            s_live.up = 1;
            rc = 0;
        } else {
            VK_LOG("cannot start: %s\n", why);
            live_release();
        }
    }
    fflush(stderr);
    ReleaseSRWLockExclusive(&s_live.lock);
    return rc;
}

void rsx_vk_live_stop(void)
{
    AcquireSRWLockExclusive(&s_live.lock);
    if (s_live.up) {
        live_release();
        s_live.up = 0;
        VK_LOG("shut down\n");
        fflush(stderr);
    }
    ReleaseSRWLockExclusive(&s_live.lock);
}

int rsx_vk_live_dxc_ready(void)
{
    return rsx_vk_shader_dxc_init() == 0 ? 1 : 0;
}

int rsx_vk_live_compile_shader(char stage, const char* entry, const char* hlsl,
                               size_t len, int strict, void** out_spirv,
                               size_t* out_size, char** out_err)
{
    return rsx_vk_shader_compile(stage, entry, hlsl, len, strict,
                                 out_spirv, out_size, out_err);
}

void rsx_vk_live_thread_release(void)
{
    rsx_vk_shader_thread_release();
}

/* The recorder of rsx_vk_cmd.c only lives for its test: the game's lists are
 * recorded by rsx_vk_dx_list.c. The lock is held. */
static int live_cmd_test(void)
{
    static rsx_vk_cmd cmd;
    if (rsx_vk_cmd_init(&cmd, &s_live.bind, RSX_VK_UPLOAD_BYTES))
        return -1;
    const int bad = rsx_vk_cmd_test(&cmd, &s_live.pipes);
    rsx_vk_cmd_shutdown(&cmd);
    return bad;
}

int rsx_vk_live_shader_test(const rsx_vk_shader_hooks* hooks)
{
    if (!s_live.up)
        return -1;
    if (rsx_vk_shader_dxc_init() != 0)
        return -1;
    const char* dir = getenv("RSX_VULKAN_SHADER_TEST");
    const char* pdir = getenv("RSX_VULKAN_PIPELINE_TEST");
    if ((s_live.device.validation || (dir && dir[0])) && rsx_vk_shader_test(&s_live.device, hooks))
        return -1;
    if (s_live.device.validation) {
        AcquireSRWLockExclusive(&s_live.lock);
        int bad = s_live.up ? live_cmd_test() : -1;
        if (!bad)
            bad = rsx_vk_dx_test();
        ReleaseSRWLockExclusive(&s_live.lock);
        if (bad)
            return -1;
    }
    if (!s_live.device.validation && !(pdir && pdir[0]))
        return 0;
    return rsx_vk_pipeline_test(&s_live.pipes, hooks, pdir);
}
