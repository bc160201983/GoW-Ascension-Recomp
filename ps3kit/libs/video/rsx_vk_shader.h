/*
 * ps3recomp - Windows live renderer on Vulkan: HLSL to SPIR-V compilation via
 * dxcompiler.dll, stage-specific binding shifts and SPIR-V validation.
 *
 * Binding shifts match README part 6 (repeated for register spaces 0, 1 and 2):
 *   Pixel  (ps_6_0): b+0,   t+100, s+200  (+ -fvk-use-dx-position-w)
 *   Vertex (vs_6_0): b+300, t+400, s+500  (+ -fvk-support-nonzero-base-vertex)
 *   Compute(cs_6_0): b+0,   t+100, s+200, u+300
 */
#ifndef PS3RECOMP_RSX_VK_SHADER_H
#define PS3RECOMP_RSX_VK_SHADER_H

#include "rsx_vk_device.h"
#include "rsx_vk_live.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RSX_VK_SPIRV_MAGIC 0x07230203u

/* Vertex shaders: the root buffers t20 and t21 (GP_PULL) are at set 3 instead of
 * set 0. Their addresses change with every draw; apart, the set with the textures
 * stays the same between draws. No HLSL text uses space3. */
#define RSX_VK_PULL_SET     3u
#define RSX_VK_PULL_BINDING 420u   /* t20 behind the vertex stage's t shift */

/* Loads dxcompiler.dll with SPIR-V support (RSX_VULKAN_DXC_DIR, <exe>\vulkan,
 * LD_PSO_DXC_DIR, the exe directory, then VULKAN_SDK\Bin). Thread safe. Returns 0 on success. */
int  rsx_vk_shader_dxc_init(void);

/* Compiles HLSL text to Vulkan 1.2 SPIR-V. stage: 'V', 'P', or 'C'.
 * entry may be NULL (defaults to "main"). strict != 0 adds -Gis for vertex.
 * On success returns 0 and sets malloc'd *out_spirv / *out_size.
 * On failure returns -1 and optionally sets malloc'd *out_err. */
int  rsx_vk_shader_compile(char stage, const char* entry, const char* hlsl, size_t len,
                           int strict, void** out_spirv, size_t* out_size, char** out_err);

/* Releases the calling thread's compiler: call it before a thread that compiled ends. */
void rsx_vk_shader_thread_release(void);

/* Creates a VkShaderModule after basic SPIR-V header checks. Returns 0 on success. */
int  rsx_vk_shader_create_module(rsx_vk_device* vk, const void* spirv, size_t size,
                                 VkShaderModule* out);

/* Validates SPIR-V via vkCreateShaderModule (and spirv-val.exe if VULKAN_SDK is set).
 * Returns 0 on success; on failure writes a reason to err_buf and returns -1. */
int  rsx_vk_shader_validate_spirv(rsx_vk_device* vk, const void* spirv, size_t size,
                                  const char* temp_dir, int* spirv_val_ran,
                                  char* err_buf, size_t err_cap);

/* Runs the smoke test (spaces 0-2) and, when RSX_VULKAN_SHADER_TEST=<dir> is set,
 * compiles, cache-roundtrips and validates every vs_*.hlsl and ps_*.hlsl file in <dir>
 * through the renderer's hooks. Every failure is printed. Returns 0 if all pass. */
int  rsx_vk_shader_test(rsx_vk_device* vk, const rsx_vk_shader_hooks* hooks);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_VK_SHADER_H */
