/* FPDYN v2 (2026-12-17): lean state-free pixel shader form (rsx_fp_dyn.inc). */
#ifndef PS3RECOMP_RSX_FP_DYN_H
#define PS3RECOMP_RSX_FP_DYN_H
#include "rsx_fp_uber.h"
#ifdef __cplusplus
extern "C" {
#endif
/* cbuffer FPDyn (b2, 784 bytes, aligned to 1024-byte slot stride):
 *   u[16]  : x=flags (1 cube, 2 vol, 32 shadow, 64 linear, 128 unnorm_sh, 256 scale_sh, 512 edge_sh, 1024 surf_scale),
 *            y=gamma_mask, z=shadow_func, w=0
 *   o      : x=out_flags (1 srgb, 16 wpos, 32 bottom, 64 integer, 128 scaled, 256 alpha_test), y=alpha_func, z=win_h, w=0
 *   us[16] : xy=unnorm texel scale ((1,1) normalized, (1/w,1/h) unnormalized), zw=expand (mul,add) when ex=0
 *   ex[16] : xy=expand (mul,add) when ex=1, zw=0
 */
typedef struct rsx_fp_dyn_cb {
    u32 u[16][4];
    u32 o[4];
    float us[16][4];
    float ex[16][4];
} rsx_fp_dyn_cb;
int rsx_fp_dyn_pack(const rsx_fp_uber_knobs* k, int mrt, u32 shadow_units, int alpha_on, u32 static_2d_mask,
                    rsx_fp_dyn_cb* cb);
#ifdef __cplusplus
}
#endif
#endif
