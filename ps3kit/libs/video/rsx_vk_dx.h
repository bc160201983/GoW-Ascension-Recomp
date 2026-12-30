/*
 * ps3recomp - the Vulkan renderer's stand-ins for the DirectX 12 objects
 * rsx_live_draw.c uses (README part 4). The renderer keeps calling g.dev,
 * g.queue, g.list and g.swap; with RSX_VULKAN=1 those are ours and do the work
 * with Vulkan. No Vulkan types here.
 */
#ifndef PS3RECOMP_RSX_VK_DX_H
#define PS3RECOMP_RSX_VK_DX_H

#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(PS3RECOMP_RSX_WIN_VULKAN)

/* After rsx_vk_live_start. NULL with the reason on stderr. */
ID3D12Device*    rsx_vk_dx_device(void);
IDXGISwapChain3* rsx_vk_dx_swapchain(unsigned width, unsigned height);
/* The graphics card, for the renderer's own vendor defaults. */
void rsx_vk_dx_gpu(unsigned* vendor, unsigned* device, unsigned long long* vram_mb, int* depth_bounds);
/* The next graphics pipeline this thread makes has the depth bounds test. */
void rsx_vk_dx_depth_bounds_next(int on);
/* D3DCompile: DirectX 12 runs call the real one, Vulkan runs make SPIR-V. */
HRESULT rsx_vk_dx_d3dcompile(const void* src, SIZE_T len, const char* name, const D3D_SHADER_MACRO* defines,
                             ID3DInclude* include, const char* entry, const char* target,
                             UINT flags1, UINT flags2, ID3DBlob** code, ID3DBlob** errors);
/* Pipeline cache path and save for the active GPU (pipeline warm-up). */
const char* rsx_vk_dx_pipeline_cache_path(int* loaded_from_file);
void        rsx_vk_dx_pipeline_cache_managed(int on);
int         rsx_vk_dx_pipeline_cache_save(void);
/* Stops all submits and presents and waits for the graphics card. Objects are
 * left for the process exit: other threads may still be recording. */
void rsx_vk_dx_stop(void);

#else

static inline ID3D12Device*    rsx_vk_dx_device(void) { return NULL; }
static inline IDXGISwapChain3* rsx_vk_dx_swapchain(unsigned w, unsigned h) { (void)w; (void)h; return NULL; }
static inline void rsx_vk_dx_gpu(unsigned* vendor, unsigned* device, unsigned long long* vram_mb, int* depth_bounds)
{
    *vendor = 0; *device = 0; *vram_mb = 0; *depth_bounds = 0;
}
static inline void rsx_vk_dx_depth_bounds_next(int on) { (void)on; }
static inline HRESULT rsx_vk_dx_d3dcompile(const void* src, SIZE_T len, const char* name,
        const D3D_SHADER_MACRO* defines, ID3DInclude* include, const char* entry, const char* target,
        UINT flags1, UINT flags2, ID3DBlob** code, ID3DBlob** errors)
{
    return D3DCompile(src, len, name, defines, include, entry, target, flags1, flags2, code, errors);
}
static inline const char* rsx_vk_dx_pipeline_cache_path(int* loaded_from_file)
{
    if (loaded_from_file) *loaded_from_file = 0;
    return NULL;
}
static inline void rsx_vk_dx_pipeline_cache_managed(int on) { (void)on; }
static inline int  rsx_vk_dx_pipeline_cache_save(void) { return -1; }
static inline void rsx_vk_dx_stop(void) {}

#endif

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_VK_DX_H */
