/*
 * ps3recomp - what rsx_live_draw.c calls when RSX_VULKAN=1. No Vulkan types
 * here, so the DirectX 12 renderer does not need the Vulkan headers.
 */
#ifndef PS3RECOMP_RSX_VK_LIVE_H
#define PS3RECOMP_RSX_VK_LIVE_H

#include <stddef.h>

/* How much of its buffer a root SRV with a moving offset shows (rsx_vk_dx_shader.c). The vertex rings are made this
 * much longer on Vulkan (ld_vk_ring_room), so every draw in them finds the same descriptor set. */
#define RSX_VK_ROOT_VIEW_BYTES (64u << 20)

#ifdef __cplusplus
extern "C" {
#endif

/* One built-in shader of rsx_live_draw.c as SPIR-V. vs set: a full-screen pass
 * of vs + code (the pixel shader). vs NULL: code is a compute shader. */
typedef struct rsx_vk_builtin {
    const char* name;
    void*       vs;          /* malloc'd, the caller frees */
    size_t      vs_size;
    void*       code;        /* malloc'd, the caller frees */
    size_t      size;
    unsigned    rt_format;   /* DXGI_FORMAT of the colour target, 0: depth only */
    int         blend;       /* premultiplied alpha */
} rsx_vk_builtin;

/* Callbacks into rsx_live_draw.c so the startup shader test exercises the
 * renderer's own ld_dxc_compile(), text rewrites and separate Vulkan disk cache. */
typedef struct rsx_vk_shader_hooks {
    int         (*compile)(char stage, const char* hlsl, size_t len, int strict,
                           void** out_code, size_t* out_size, char** out_err);
    char*       (*rewrite_vs_strict)(const char* hlsl, size_t len);
    char*       (*rewrite_ps_regs)(const char* hlsl, size_t len);
    int         (*cache_roundtrip)(char stage, const char* hlsl, size_t len, int strict,
                                   const void* code, size_t size, char* err, size_t err_cap);
    const char* (*cache_dir)(void);
    /* Built-in shader number index. 0: there is none, 1: converted, -1: failed. */
    int         (*builtin)(unsigned index, rsx_vk_builtin* out);
} rsx_vk_shader_hooks;

#if !defined(PS3RECOMP_RSX_WIN_VULKAN)
/* A build without the option: starting fails and says why. */
#include <stdio.h>
static inline void rsx_vk_live_cache_dir(const char* dir) { (void)dir; }
static inline int rsx_vk_live_start(void* hwnd)
{
    (void)hwnd;
    fprintf(stderr, "[vulkan] cannot start: this build has no Vulkan support (PS3RECOMP_RSX_WIN_VULKAN)\n");
    return -1;
}
static inline void rsx_vk_live_stop(void) {}
static inline int  rsx_vk_live_dxc_ready(void) { return 0; }
static inline int  rsx_vk_live_compile_shader(char stage, const char* entry, const char* hlsl,
                                              size_t len, int strict, void** out_spirv,
                                              size_t* out_size, char** out_err)
{
    (void)stage; (void)entry; (void)hlsl; (void)len; (void)strict;
    if (out_spirv) *out_spirv = NULL;
    if (out_size) *out_size = 0;
    if (out_err) *out_err = NULL;
    return -1;
}
static inline int  rsx_vk_live_shader_test(const rsx_vk_shader_hooks* hooks) { (void)hooks; return -1; }
static inline void rsx_vk_live_thread_release(void) {}
#else

/* Device and swap chain for the game window (an HWND). 0 on success, else -1
 * with the reason on stderr and nothing left open. */
void rsx_vk_live_cache_dir(const char* dir);   /* the pipeline cache file's folder; before the start */
int  rsx_vk_live_start(void* hwnd);

/* Releases everything. Safe to call twice. */
void rsx_vk_live_stop(void);

/* Returns 1 if SPIR-V capable DXC is ready, else 0. */
int  rsx_vk_live_dxc_ready(void);

/* Compiles HLSL to Vulkan SPIR-V via dxcompiler.dll. Returns 0 on success. */
int  rsx_vk_live_compile_shader(char stage, const char* entry, const char* hlsl,
                                size_t len, int strict, void** out_spirv,
                                size_t* out_size, char** out_err);

/* Runs the shader and pipeline start-up tests when validation is on. With
 * RSX_VULKAN_SHADER_TEST or RSX_VULKAN_PIPELINE_TEST=<dir> also on the saved
 * shaders in <dir>. Returns 0 on pass, -1 on fail. */
int  rsx_vk_live_shader_test(const rsx_vk_shader_hooks* hooks);

/* Releases this thread's DXC compiler instance (for exiting worker threads). */
void rsx_vk_live_thread_release(void);

#endif /* PS3RECOMP_RSX_WIN_VULKAN */

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_VK_LIVE_H */
