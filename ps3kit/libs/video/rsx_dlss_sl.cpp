/* The bridge to NVIDIA Streamline is not part of this repository: these no-op functions keep the callers in rsx_dlss.h linking, and DLSS stays off. */

#include "rsx_dlss_sl.h"

#include <cstring>

extern "C" {

int rsx_dlss_sl_init(const wchar_t*, int, int, int, int) { return 0; }
void rsx_dlss_sl_shutdown(void) {}
int rsx_dlss_sl_set_device(void*, const void*, rsx_dlss_caps_t* out_caps)
{
    if (out_caps) std::memset(out_caps, 0, sizeof(*out_caps));
    return 0;
}
int rsx_dlss_sl_refresh_fg_caps(rsx_dlss_caps_t* out_caps)
{
    if (out_caps) std::memset(out_caps, 0, sizeof(*out_caps));
    return 0;
}
int rsx_dlss_sl_create_queue(void*, const void*, void** out_queue)
{
    if (out_queue) *out_queue = nullptr;
    return 0;
}
int rsx_dlss_sl_create_swapchain(void*, void*, void*, const void*, void** out_sc1)
{
    if (out_sc1) *out_sc1 = nullptr;
    return 0;
}
int rsx_dlss_sl_get_native_swapchain(void*, void** out_native_sc)
{
    if (out_native_sc) *out_native_sc = nullptr;
    return 0;
}
int rsx_dlss_sl_sr_set_options(rsx_dlss_mode_t, rsx_dlss_preset_t, uint32_t, uint32_t, int) { return 0; }
int rsx_dlss_sl_sr_optimal_size(rsx_dlss_mode_t, uint32_t, uint32_t, uint32_t* out_ren_w, uint32_t* out_ren_h)
{
    if (out_ren_w) *out_ren_w = 0;
    if (out_ren_h) *out_ren_h = 0;
    return 0;
}
rsx_dlss_mode_t rsx_dlss_sl_sr_fit_mode(rsx_dlss_mode_t req_mode, uint32_t, uint32_t, uint32_t, uint32_t)
{
    return req_mode;
}
int rsx_dlss_sl_set_constants(const rsx_dlss_constants_t*) { return 0; }
int rsx_dlss_sl_sr_eval(void*, const rsx_dlss_sr_eval_t*) { return 0; }
int rsx_dlss_sl_fg_frame(const rsx_dlss_fg_frame_t* fg)
{
    if (fg) {
        if (fg->out_frames_presented) *fg->out_frames_presented = 0;
        if (fg->out_fg_status)        *fg->out_fg_status        = 0;
    }
    return 0;
}
int rsx_dlss_sl_reflex_set_options(rsx_reflex_mode_t, uint32_t) { return 0; }
void rsx_dlss_sl_reflex_sleep(uint32_t) {}
void rsx_dlss_sl_pcl_marker(rsx_pcl_marker_t, uint32_t) {}
int rsx_dlss_sl_reflex_get_latency(float* out_sim_ms, float* out_render_ms, float* out_present_ms, float* out_gpu_ms, float* out_total_ms)
{
    if (out_sim_ms)     *out_sim_ms     = 0.0f;
    if (out_render_ms)  *out_render_ms  = 0.0f;
    if (out_present_ms) *out_present_ms = 0.0f;
    if (out_gpu_ms)     *out_gpu_ms     = 0.0f;
    if (out_total_ms)   *out_total_ms   = 0.0f;
    return 0;
}

} /* extern "C" */
