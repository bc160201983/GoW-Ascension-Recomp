#pragma once

/*
 * rsx_dlss_sl.h -- Plain-C ABI bridge to NVIDIA Streamline 2.14.16
 * (DLSS Super Resolution / DLAA, DLSS Frame Generation / MFG, Reflex, PCL).
 *
 * Implemented in rsx_dlss_sl.cpp (C++20). All Streamline symbols are resolved
 * dynamically from sl.interposer.dll at runtime via LoadLibraryExW +
 * GetProcAddress + slGetFeatureFunction (no static link to sl.interposer.lib).
 */

#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum rsx_dlss_mode_t {
    RSX_DLSS_MODE_OFF         = 0,
    RSX_DLSS_MODE_DLAA        = 1,
    RSX_DLSS_MODE_QUALITY     = 2,
    RSX_DLSS_MODE_BALANCED    = 3,
    RSX_DLSS_MODE_PERFORMANCE = 4,
    RSX_DLSS_MODE_ULTRA_PERF  = 5
} rsx_dlss_mode_t;

typedef enum rsx_dlss_preset_t {
    RSX_DLSS_PRESET_DEFAULT = 0,
    RSX_DLSS_PRESET_J       = 1,
    RSX_DLSS_PRESET_K       = 2,
    RSX_DLSS_PRESET_L       = 3,
    RSX_DLSS_PRESET_M       = 4
} rsx_dlss_preset_t;

typedef enum rsx_dlss_fg_mode_t {
    RSX_DLSS_FG_OFF  = 0,
    RSX_DLSS_FG_2X   = 1,
    RSX_DLSS_FG_3X   = 2,
    RSX_DLSS_FG_4X   = 3,
    RSX_DLSS_FG_AUTO = 4
} rsx_dlss_fg_mode_t;

typedef enum rsx_reflex_mode_t {
    RSX_REFLEX_OFF   = 0,
    RSX_REFLEX_ON    = 1,
    RSX_REFLEX_BOOST = 2
} rsx_reflex_mode_t;

typedef enum rsx_pcl_marker_t {
    RSX_PCL_SIM_START         = 0,
    RSX_PCL_SIM_END           = 1,
    RSX_PCL_RENDER_START      = 2,
    RSX_PCL_RENDER_END        = 3,
    RSX_PCL_PRESENT_START     = 4,
    RSX_PCL_PRESENT_END       = 5,
    RSX_PCL_OOB_PRESENT_START = 6,
    RSX_PCL_OOB_PRESENT_END   = 7,
    RSX_PCL_INPUT_SAMPLE      = 8
} rsx_pcl_marker_t;

typedef struct rsx_dlss_caps_t {
    int      sr_supported;
    int      fg_supported;
    int      reflex_supported;
    int      pcl_supported;
    int      reflex_low_latency_avail;
    uint32_t fg_max_gen_frames;
    int      fg_vsync_avail;
    int      fg_dynamic_avail;
    uint32_t sr_ver[3];
    uint32_t fg_ver[3];
} rsx_dlss_caps_t;

typedef struct rsx_dlss_constants_t {
    uint32_t frame_index;
    float    view_to_clip[16];
    float    clip_to_view[16];
    float    clip_to_prev_clip[16];
    float    prev_clip_to_clip[16];
    float    jitter_x;
    float    jitter_y;
    float    mvec_scale_x;
    float    mvec_scale_y;
    float    cam_pos[3];
    float    cam_up[3];
    float    cam_right[3];
    float    cam_fwd[3];
    float    cam_near;
    float    cam_far;
    float    cam_fovy;
    float    cam_aspect;
    int      depth_inverted;
    int      cam_motion_included;
    int      reset;
} rsx_dlss_constants_t;

typedef struct rsx_dlss_sr_eval_t {
    void*    color_in;
    uint32_t color_in_state;
    uint32_t in_w;
    uint32_t in_h;
    void*    color_out;
    uint32_t color_out_state;
    uint32_t out_w;
    uint32_t out_h;
    void*    depth;
    uint32_t depth_state;
    uint32_t depth_w;
    uint32_t depth_h;
    void*    mv;
    uint32_t mv_state;
    uint32_t mv_w;
    uint32_t mv_h;
    uint32_t frame_index;
    int      valid_until_present;
} rsx_dlss_sr_eval_t;

typedef struct rsx_dlss_fg_frame_t {
    int                enable;
    rsx_dlss_fg_mode_t fg_mode;
    float              dynamic_target_fps;
    uint32_t           frame_index;
    uint32_t           num_backbuffers;
    uint32_t           color_w;
    uint32_t           color_h;
    uint32_t           color_fmt;
    void*              depth;
    uint32_t           depth_state;
    uint32_t           depth_w;
    uint32_t           depth_h;
    uint32_t           depth_fmt;
    void*              mv;
    uint32_t           mv_state;
    uint32_t           mv_w;
    uint32_t           mv_h;
    uint32_t           mv_fmt;
    void*              hudless;
    uint32_t           hudless_state;
    uint32_t           hudless_w;
    uint32_t           hudless_h;
    uint32_t           hudless_fmt;
    void*              ui_color;
    uint32_t           ui_state;
    uint32_t           ui_w;
    uint32_t           ui_h;
    uint32_t           ui_fmt;
    void*              cmd_list;
    uint32_t*          out_frames_presented;
    uint32_t*          out_fg_status;
} rsx_dlss_fg_frame_t;

int  rsx_dlss_sl_init(const wchar_t* plugin_dir, int want_sr, int want_fg, int want_reflex, int debug_log);
void rsx_dlss_sl_shutdown(void);
int  rsx_dlss_sl_set_device(void* native_d3d12_dev, const void* adapter_luid_8b, rsx_dlss_caps_t* out_caps);
int  rsx_dlss_sl_refresh_fg_caps(rsx_dlss_caps_t* out_caps);
int  rsx_dlss_sl_create_queue(void* native_d3d12_dev, const void* queue_desc, void** out_queue);
int  rsx_dlss_sl_create_swapchain(void* native_factory, void* queue, void* hwnd, const void* scd, void** out_sc1);
int  rsx_dlss_sl_get_native_swapchain(void* proxy_sc, void** out_native_sc);
int  rsx_dlss_sl_sr_set_options(rsx_dlss_mode_t mode, rsx_dlss_preset_t preset, uint32_t out_w, uint32_t out_h, int hdr);
int  rsx_dlss_sl_sr_optimal_size(rsx_dlss_mode_t mode, uint32_t out_w, uint32_t out_h, uint32_t* out_ren_w, uint32_t* out_ren_h);
rsx_dlss_mode_t rsx_dlss_sl_sr_fit_mode(rsx_dlss_mode_t req_mode, uint32_t out_w, uint32_t out_h, uint32_t ren_w, uint32_t ren_h);
int  rsx_dlss_sl_set_constants(const rsx_dlss_constants_t* c);
int  rsx_dlss_sl_sr_eval(void* cmd_list, const rsx_dlss_sr_eval_t* ev);
int  rsx_dlss_sl_fg_frame(const rsx_dlss_fg_frame_t* fg);
int  rsx_dlss_sl_reflex_set_options(rsx_reflex_mode_t mode, uint32_t frame_limit_us);
void rsx_dlss_sl_reflex_sleep(uint32_t frame_index);
void rsx_dlss_sl_pcl_marker(rsx_pcl_marker_t marker, uint32_t frame_index);
int  rsx_dlss_sl_reflex_get_latency(float* out_sim_ms, float* out_render_ms, float* out_present_ms, float* out_gpu_ms, float* out_total_ms);

#ifdef __cplusplus
}
#endif
