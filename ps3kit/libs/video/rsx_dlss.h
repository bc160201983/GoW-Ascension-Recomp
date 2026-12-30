/* NVIDIA DLSS 4.5 (Super Resolution + DLAA) + DLSS Frame Generation (2x/3x/4x MFG + Auto/Dynamic)
 * + NVIDIA Reflex (On / On+Boost + PCL markers) for the D3D12 live-draw renderer.
 * Included once by rsx_live_draw.c right after rsx_fsr3.h (Windows D3D12 only).
 *
 * All features are strictly OFF by default (zero Streamline DLL load, zero overhead when unset),
 * DirectX 12 only (disabled under RSX_VULKAN=1), and mutually exclusive with AMD FSR3 switches.
 *
 * PGO-safe architecture: drives existing s_fsr3 flags/resources (s_fsr3.on, s_fsr3.scale_on,
 * s_fsr3.cam_on, s_fsr3.obj_on, s_fsr3.rawdepth, s_fsr3.vel, s_fsr3.mv, s_fsr3.depth, s_fsr3.upout,
 * s_fgui) so ZERO new branches are added inside hot per-draw functions in rsx_live_draw.c / cellGcmSys.c.
 *
 * Environment switches (all OFF by default):
 *   DLSS_MODE=0|dlaa|on           (dlaa: edge smoothing at the launcher's resolution; on: rendered smaller, rebuilt to it)
 *   DLSS_PRESET=default|J|K|L|M
 *   DLSS_FG=0|off|2x|3x|4x|auto
 *   DLSS_REFLEX=0|off|on|boost    (standalone or auto-promoted to on when DLSS_FG is active)
 *   DLSS_REFLEX_CAP=0|1           (1: pass PS3_FPS_LIMIT to Reflex frameLimitUs; default 0)
 *   DLSS_OBJECTS=0|1              (default 1 with SR/FG; falls back to camera-only if Disable Motion Blur is on)
 *   DLSS_DIR=<path>               (Streamline DLL dir; default <exe_dir>\dlss\, fallback <exe_dir>\)
 *   DLSS_DEBUG=0|1                (verbose [dlss-sl] Streamline logging)
 *   DLSS_FORCE=0|1                (override Disable SPU MLAA / Unlock FPS / Motion Blur patch guards for tests)
 *   DLSS_FAIL_TEST=1              (tests: SR reported by the card, but does not start; =2: stops working after 600 frames)
 *   DLSS_LODBIAS=<x>              (tests: texture sharpness on top of log2(render / output); default DLSS_LOD_EXTRA)
 */
#ifndef RSX_DLSS_H
#define RSX_DLSS_H

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "rsx_dlss_sl.h"

#define DLSS_RING 3
/* NVIDIA's guide (3.5): mip bias = log2(render / output) - 1 + epsilon. Here epsilon = 0.5: the textures were made for
 * a 1280x720 screen, so the full step only adds shimmer. */
#define DLSS_LOD_EXTRA (-0.5f)

static struct {
    int parsed;
    int sl_on;
    int dev_set;
    int sr_want, fg_want, reflex_want;
    int sr_on, fg_on, reflex_on;
    int obj_want;
    int debug_log;
    int force_on;
    int reflex_cap;
    unsigned out_w, out_h;         /* the picture DLSS makes (the launcher's resolution); see dlss_plan */
    unsigned sr_bad;               /* evaluations that failed in a row */
    unsigned long long smp_bit;    /* in every sampler's key (rsx_live_draw.c) while lod_bias is not 0 */
    int sr_stopped;                /* SR gave up while playing: SMAA for the rest of the session */
    int cw, ch; unsigned win_hold; /* the window's size, and the frames frame generation still rests after a change */
    unsigned rs, rs_back;          /* dlss_plan's render scale; the scale to go back to when DLSS did not start (else 0) */
    float lod_bias;                /* added to every mipmapped sampler (ld_rs_lodbias); 0 without DLSS */
    rsx_dlss_mode_t sr_mode;
    rsx_dlss_mode_t sr_active_mode;
    rsx_dlss_preset_t sr_preset;
    rsx_dlss_fg_mode_t fg_mode;
    rsx_reflex_mode_t reflex_mode;
    uint32_t fg_num_gen;
    float fg_dyn_fps;
    rsx_dlss_caps_t caps;
    HWND hwnd;
    IDXGISwapChain3* native_swap;
    /* 3-frame snapshot ring for DLSS-G eValidUntilPresent resources (immutable until Present consumes them). */
    ID3D12Resource* depth_ring[DLSS_RING];
    ID3D12Resource* mv_ring[DLSS_RING];
    ID3D12Resource* hudless_ring[DLSS_RING];
    ID3D12Resource* ui_ring[DLSS_RING];
    ID3D12PipelineState* ui_blend_pso;
    unsigned ring_w, ring_h;       /* swapchain / color / hudless / ui size (bw x bh) */
    unsigned dmv_w, dmv_h;         /* render-res depth / mv size (rw x rh -> enables DLSS MVLowRes dilation!) */
    /* Unified Streamline frame_index across Reflex/PCL, Common Constants, DLSS SR, and DLSS-G. */
    uint32_t frame_idx;
    int frame_open;
    int consts_valid;
    uint32_t consts_frame;
    int dmv_ring_valid;
    uint32_t dmv_ring_frame;
    int ui_ring_valid;
    uint32_t ui_ring_frame;
    /* Previous frame's RSX->D3D12 viewport affine mapping (for exact clip_to_prev_clip). */
    int have_prev_vp;
    double prev_a[3], prev_b[3];
    /* Telemetry windows (first print after 5s, then every 10s). */
    unsigned long long sr_win_us, fg_win_us, reflex_win_us;
    int sr_logged, fg_logged, reflex_logged;
    unsigned sr_win_ok, sr_win_skip, sr_fails;
    unsigned long long sr_tot;
    unsigned fg_win_game, fg_win_en, fg_win_gen, fg_win_off, fg_win_pres, fg_win_scene, fg_win_cuts, fg_fails;
    uint32_t fg_last_status;
    int fg_status_warned;
} s_dlss;

static int dlss_sr_active(void) { return s_dlss.sr_on; }
static int dlss_fg_active(void) { return s_dlss.fg_on; }
static int dlss_any_active(void) { return s_dlss.sr_on || s_dlss.sr_stopped || s_dlss.fg_on; }   /* the in-game menu: AMD FSR cannot be used */
static int dlss_fail_test(void) { static int v = -1; if (v < 0) { const char* e = getenv("DLSS_FAIL_TEST"); v = e ? atoi(e) : 0; } return v; }
static inline int dlss_window_gone(void) { return s_dlss.hwnd != NULL && !IsWindow(s_dlss.hwnd); }

static const char* dlss_mode_name(rsx_dlss_mode_t m)
{
    switch (m) {
    case RSX_DLSS_MODE_DLAA:        return "dlaa";
    case RSX_DLSS_MODE_QUALITY:     return "quality";
    case RSX_DLSS_MODE_BALANCED:    return "balanced";
    case RSX_DLSS_MODE_PERFORMANCE: return "performance";
    case RSX_DLSS_MODE_ULTRA_PERF:  return "ultra";
    default:                        return "off";
    }
}

static const char* dlss_preset_name(rsx_dlss_preset_t p)
{
    switch (p) {
    case RSX_DLSS_PRESET_J: return "J";
    case RSX_DLSS_PRESET_K: return "K";
    case RSX_DLSS_PRESET_L: return "L";
    case RSX_DLSS_PRESET_M: return "M";
    default:                return "default";
    }
}

static const char* dlss_fg_mode_name(rsx_dlss_fg_mode_t m)
{
    switch (m) {
    case RSX_DLSS_FG_2X:   return "2x";
    case RSX_DLSS_FG_3X:   return "3x";
    case RSX_DLSS_FG_4X:   return "4x";
    case RSX_DLSS_FG_AUTO: return "auto";
    default:               return "off";
    }
}

static const char* dlss_reflex_mode_name(rsx_reflex_mode_t m)
{
    switch (m) {
    case RSX_REFLEX_ON:    return "on";
    case RSX_REFLEX_BOOST: return "boost";
    default:               return "off";
    }
}

static rsx_dlss_mode_t dlss_parse_mode(const char* e)   /* QUALITY = "on": the real mode follows from the sizes */
{
    if (!e || !e[0] || !strcmp(e, "0") || !_stricmp(e, "off")) return RSX_DLSS_MODE_OFF;
    return !_stricmp(e, "dlaa") ? RSX_DLSS_MODE_DLAA : RSX_DLSS_MODE_QUALITY;
}

static rsx_dlss_preset_t dlss_parse_preset(const char* e)
{
    if (!e || !e[0] || !_stricmp(e, "default") || !strcmp(e, "0")) return RSX_DLSS_PRESET_DEFAULT;
    if (!_stricmp(e, "j")) return RSX_DLSS_PRESET_J;
    if (!_stricmp(e, "k")) return RSX_DLSS_PRESET_K;
    if (!_stricmp(e, "l")) return RSX_DLSS_PRESET_L;
    if (!_stricmp(e, "m")) return RSX_DLSS_PRESET_M;
    return RSX_DLSS_PRESET_DEFAULT;
}

static rsx_dlss_fg_mode_t dlss_parse_fg(const char* e)
{
    if (!e || !e[0] || !strcmp(e, "0") || !_stricmp(e, "off")) return RSX_DLSS_FG_OFF;
    if (!_stricmp(e, "2x") || !strcmp(e, "1") || !_stricmp(e, "on")) return RSX_DLSS_FG_2X;
    if (!_stricmp(e, "3x") || !strcmp(e, "2")) return RSX_DLSS_FG_3X;
    if (!_stricmp(e, "4x") || !strcmp(e, "3")) return RSX_DLSS_FG_4X;
    if (!_stricmp(e, "auto") || !_stricmp(e, "dynamic") || !strcmp(e, "4")) return RSX_DLSS_FG_AUTO;
    return RSX_DLSS_FG_OFF;
}

static rsx_reflex_mode_t dlss_parse_reflex(const char* e)
{
    if (!e || !e[0] || !strcmp(e, "0") || !_stricmp(e, "off")) return RSX_REFLEX_OFF;
    if (!_stricmp(e, "boost") || !_stricmp(e, "on+boost") || !strcmp(e, "2")) return RSX_REFLEX_BOOST;
    if (!_stricmp(e, "on") || !strcmp(e, "1")) return RSX_REFLEX_ON;
    return RSX_REFLEX_OFF;
}

/* Parse DLSS_* env switches once. Returns 1 if any DLSS/Reflex feature is requested and allowed. */
static int dlss_parse_env(void)
{
    if (s_dlss.parsed) return s_dlss.sr_want || s_dlss.fg_want || s_dlss.reflex_want;
    s_dlss.parsed = 1;

    const rsx_dlss_mode_t sr = dlss_parse_mode(getenv("DLSS_MODE"));
    const rsx_dlss_fg_mode_t fg = dlss_parse_fg(getenv("DLSS_FG"));
    rsx_reflex_mode_t rx = dlss_parse_reflex(getenv("DLSS_REFLEX"));
    if (sr == RSX_DLSS_MODE_OFF && fg == RSX_DLSS_FG_OFF && rx == RSX_REFLEX_OFF)
        return 0;   /* Strictly default OFF: zero logging, zero DLL load */

    /* Mutually exclusive with AMD FSR 3.1 switches */
    if (fsr3_env_on("FSR3_FG") || fsr3_env_on("FSR3_SCALE") || fsr3_env_on("FSR3_NATIVE_AA")) {
        printf("[dlss] skipped: AMD FSR 3.1 switch is active (mutually exclusive)\n");
        fflush(stdout);
        return 0;
    }

    s_dlss.force_on = fsr3_env_on("DLSS_FORCE");
    s_dlss.debug_log = fsr3_env_on("DLSS_DEBUG");
    s_dlss.reflex_cap = fsr3_env_on("DLSS_REFLEX_CAP");
    {
        const char* dfps = getenv("DLSS_FG_TARGET_FPS");
        if (dfps && atof(dfps) > 1.0) s_dlss.fg_dyn_fps = (float)atof(dfps);
    }

    s_dlss.sr_mode = sr;
    s_dlss.sr_preset = dlss_parse_preset(getenv("DLSS_PRESET"));
    s_dlss.fg_mode = fg;
    s_dlss.sr_want = (sr != RSX_DLSS_MODE_OFF);
    s_dlss.fg_want = (fg != RSX_DLSS_FG_OFF);

    /* Patch checks for SR / FG (Reflex standalone does not require MLAA/Unlock patches) */
    if ((s_dlss.sr_want || s_dlss.fg_want) &&
        !fsr3_patch("Disable SPU MLAA - God of War: Ascension (01)", "Disable SPU MLAA") &&
        !s_dlss.force_on) {
        printf("[dlss] SR/FG disabled: 'Disable SPU MLAA' patch is required (set DLSS_FORCE=1 to override)\n");
        s_dlss.sr_want = 0; s_dlss.sr_mode = RSX_DLSS_MODE_OFF;
        s_dlss.fg_want = 0; s_dlss.fg_mode = RSX_DLSS_FG_OFF;
    }
    if (s_dlss.fg_want && !fsr3_patch("Unlock FPS", "Unlock FPS") && !s_dlss.force_on) {
        printf("[dlss] FG disabled: 'Unlock FPS' patch is required (set DLSS_FORCE=1 to override)\n");
        s_dlss.fg_want = 0; s_dlss.fg_mode = RSX_DLSS_FG_OFF;
    }

    /* DLSS-G requires Reflex active: auto-promote off -> on */
    if (s_dlss.fg_want && rx == RSX_REFLEX_OFF)
        rx = RSX_REFLEX_ON;
    s_dlss.reflex_mode = rx;
    s_dlss.reflex_want = (rx != RSX_REFLEX_OFF);

    /* Moving-object motion vectors: default ON when SR or FG is wanted; graceful fallback to camera-only */
    if (s_dlss.sr_want || s_dlss.fg_want) {
        const char* oe = getenv("DLSS_OBJECTS");
        s_dlss.obj_want = !(oe && oe[0] == '0');
        if (s_dlss.obj_want && fsr3_patch("Disable Motion Blur", "Disable Motion Blur") && !s_dlss.force_on) {
            printf("[dlss] moving objects off: 'Disable Motion Blur' patch is on (using camera-only motion vectors)\n");
            s_dlss.obj_want = 0;
        }
    }

    return s_dlss.sr_want || s_dlss.fg_want || s_dlss.reflex_want;
}

/* Called in rsx_live_draw_init BEFORE CreateDXGIFactory1 (when !s_ld_vk). */
static int dlss_init_early(void)
{
    if (!dlss_parse_env()) return 0;

    wchar_t dir[MAX_PATH] = L"";
    const char* env_dir = getenv("DLSS_DIR");
    if (env_dir && env_dir[0]) {
        MultiByteToWideChar(CP_UTF8, 0, env_dir, -1, dir, MAX_PATH);
        dir[MAX_PATH - 1] = 0;
    } else {
        wchar_t exe_dir[MAX_PATH] = L"";
        GetModuleFileNameW(NULL, exe_dir, MAX_PATH);
        wchar_t* slash = wcsrchr(exe_dir, L'\\');
        if (slash) *slash = 0;
        wchar_t probe[MAX_PATH + 64];
        _snwprintf(probe, MAX_PATH + 63, L"%ls\\dlss\\sl.interposer.dll", exe_dir);
        probe[MAX_PATH + 63] = 0;
        if (GetFileAttributesW(probe) != INVALID_FILE_ATTRIBUTES) {
            _snwprintf(dir, MAX_PATH - 1, L"%ls\\dlss", exe_dir);
            dir[MAX_PATH - 1] = 0;
        } else {
            wcsncpy(dir, exe_dir, MAX_PATH - 1);
            dir[MAX_PATH - 1] = 0;
        }
    }

    const int want_rx = s_dlss.reflex_want || s_dlss.sr_want || s_dlss.fg_want;
    if (!rsx_dlss_sl_init(dir, s_dlss.sr_want, s_dlss.fg_want, want_rx, s_dlss.debug_log)) {
        printf("[dlss] Streamline unavailable in %ls; continuing with standard D3D12 rendering\n", dir);
        fflush(stdout);
        s_dlss.sl_on = 0;
        s_dlss.sr_want = 0; s_dlss.fg_want = 0; s_dlss.reflex_want = 0;
        return 0;
    }
    s_dlss.sl_on = 1;
    return 1;
}

/* Called in rsx_live_draw_init right after g.dev is created (before CreateCommandQueue). */
static int dlss_set_device(ID3D12Device* dev)
{
    if (!s_dlss.sl_on || !dev) return 0;
    LUID luid;
    memset(&luid, 0, sizeof luid);
    dev->lpVtbl->GetAdapterLuid(dev, &luid);
    memset(&s_dlss.caps, 0, sizeof s_dlss.caps);
    if (!rsx_dlss_sl_set_device(dev, &luid, &s_dlss.caps)) {
        printf("[dlss] Streamline device setup unavailable; continuing with standard D3D12 rendering\n");
        fflush(stdout);
        rsx_dlss_sl_shutdown();
        s_dlss.sl_on = 0; s_dlss.dev_set = 0;
        s_dlss.sr_want = 0; s_dlss.fg_want = 0; s_dlss.reflex_want = 0;
        return 0;
    }
    const rsx_dlss_caps_t* c = &s_dlss.caps;
    printf("[dlss] caps: sr=%d fg=%d (max=%u dyn=%d vsync=%d) reflex=%d (ll=%d) pcl=%d (sr=%u.%u.%u fg=%u.%u.%u)\n",
           c->sr_supported, c->fg_supported, (unsigned)c->fg_max_gen_frames,
           c->fg_dynamic_avail, c->fg_vsync_avail,
           c->reflex_supported, c->reflex_low_latency_avail, c->pcl_supported,
           (unsigned)c->sr_ver[0], (unsigned)c->sr_ver[1], (unsigned)c->sr_ver[2],
           (unsigned)c->fg_ver[0], (unsigned)c->fg_ver[1], (unsigned)c->fg_ver[2]);
    fflush(stdout);

    if (s_dlss.sr_want && !c->sr_supported) {
        printf("[dlss] SR not supported on this GPU/driver\n");
        s_dlss.sr_want = 0; s_dlss.sr_mode = RSX_DLSS_MODE_OFF;
    }
    if (s_dlss.fg_want && (!c->fg_supported || !c->reflex_supported)) {
        printf("[dlss] FG not supported on this GPU/OS (requires RTX 40/50 + HAGS + Reflex)\n");
        s_dlss.fg_want = 0; s_dlss.fg_mode = RSX_DLSS_FG_OFF;
    }

    if (c->reflex_supported) {
        uint32_t limit_us = 0;
        if (s_dlss.reflex_cap) {
            const char* fl = getenv("PS3_FPS_LIMIT");
            const double fps = fl ? atof(fl) : 0.0;
            if (fps > 1.0) limit_us = (uint32_t)(1000000.0 / fps + 0.5);
        }
        if (rsx_dlss_sl_reflex_set_options(s_dlss.reflex_mode, limit_us)) {
            s_dlss.reflex_on = (s_dlss.reflex_mode != RSX_REFLEX_OFF) || c->pcl_supported;
            printf("[dlss] Reflex configured: mode=%s frameLimitUs=%u lowLatencyAvailable=%d\n",
                   dlss_reflex_mode_name(s_dlss.reflex_mode), (unsigned)limit_us, c->reflex_low_latency_avail);
            fflush(stdout);
        }
    }

    s_dlss.dev_set = 1;
    return 1;
}

static int dlss_wants_sr(void)
{
    return s_dlss.sl_on && s_dlss.dev_set && s_dlss.sr_want && s_dlss.caps.sr_supported;
}

/* The sizes. The launcher's resolution (PS3_RENDER_SCALE, percent of 1280x720) stays the size of the finished picture:
 * DLAA renders at it; DLSS renders at the smallest whole multiple of 1280x720 that is at least half of it (this
 * renderer scales in whole steps), so 1080p and 1440p come from 720p, 4K and 5K from 1440p. Called when DLSS is known
 * to work and before anything is sized: on a PC without it the game keeps the launcher's resolution and SMAA.
 * rs: the scale chosen so far; returns the one to render at. */
static unsigned dlss_plan(unsigned rs, unsigned w, unsigned h)
{
    s_dlss.out_w = w * rs; s_dlss.out_h = h * rs;
    if (!dlss_wants_sr()) return rs;
    const char* e = getenv("LD_RES_SCALE") ? NULL : getenv("PS3_RENDER_SCALE");
    unsigned pct = e ? (unsigned)atoi(e) : 0;
    if (pct < 100u || pct > 400u) pct = rs * 100u;
    const unsigned low = (pct + 199u) / 200u;
    s_dlss.rs_back = rs;           /* until it runs */
    if (s_dlss.sr_mode != RSX_DLSS_MODE_DLAA && low < rs) {
        rs = low;
        s_dlss.out_w = w * pct / 100u; s_dlss.out_h = h * pct / 100u;
    }
    e = getenv("DLSS_LODBIAS");
    s_dlss.lod_bias = log2f((float)(w * rs) / (float)s_dlss.out_w) + (e && e[0] ? (float)atof(e) : DLSS_LOD_EXTRA); s_dlss.smp_bit = 1ull << 61;
    printf("[dlss] rendering at %ux%u for a %ux%u picture, textures read %.2f mip levels finer\n",
           w * rs, h * rs, s_dlss.out_w, s_dlss.out_h, -s_dlss.lod_bias);
    s_dlss.rs = rs;
    return rs;
}

static int dlss_create_queue(ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* qd, ID3D12CommandQueue** out_q)
{
    if (s_dlss.sl_on && s_dlss.dev_set) {
        void* q = NULL;
        if (rsx_dlss_sl_create_queue(dev, qd, &q) && q) {
            *out_q = (ID3D12CommandQueue*)q;
            return 1;
        }
    }
    return SUCCEEDED(dev->lpVtbl->CreateCommandQueue(dev, qd, &IID_ID3D12CommandQueue, (void**)out_q)) ? 1 : 0;
}

static int dlss_make_swapchain(void* factory, ID3D12CommandQueue* q, HWND hwnd,
                               const DXGI_SWAP_CHAIN_DESC1* scd, IDXGISwapChain1** out_sc1)
{
    if (!s_dlss.sl_on || !s_dlss.dev_set) return 0;
    void* sc = NULL;
    if (rsx_dlss_sl_create_swapchain(factory, q, hwnd, scd, &sc) && sc) {
        s_dlss.hwnd = hwnd;
        *out_sc1 = (IDXGISwapChain1*)sc;
        return 1;
    }
    return 0;
}

static float dlss_halton(int idx, int base)
{
    float f = 1.0f, r = 0.0f;
    int i = idx;
    while (i > 0) {
        f /= (float)base;
        r += f * (float)(i % base);
        i /= base;
    }
    return r;
}

static void dlss_jitter_set(void)
{
    if (s_fsr3.phases <= 0) { s_fsr3.jx = s_fsr3.jy = 0.0f; return; }
    const int idx = (s_fsr3.jit_index % s_fsr3.phases) + 1;
    s_fsr3.jx = dlss_halton(idx, 2) - 0.5f;
    s_fsr3.jy = dlss_halton(idx, 3) - 0.5f;
}

static void dlss_ensure_frame_started(void)
{
    if (!s_dlss.sl_on || !s_dlss.dev_set || s_dlss.frame_open) return;
    if (s_dlss.caps.reflex_supported)
        rsx_dlss_sl_reflex_sleep(s_dlss.frame_idx);
    if (s_dlss.caps.pcl_supported) {
        rsx_dlss_sl_pcl_marker(RSX_PCL_SIM_START, s_dlss.frame_idx);
        rsx_dlss_sl_pcl_marker(RSX_PCL_RENDER_START, s_dlss.frame_idx);
    }
    s_dlss.frame_open = 1;
}

/* Allocate a DEFAULT-heap 2D texture resting in NON_PIXEL_SHADER_RESOURCE (no UAV needed for ring copies). */
static ID3D12Resource* dlss_ring_tex(ID3D12Device* dev, unsigned w, unsigned h, DXGI_FORMAT fmt, const wchar_t* name)
{
    D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd; memset(&rd, 0, sizeof rd);
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = fmt; rd.SampleDesc.Count = 1;
    ID3D12Resource* r = NULL;
    if (FAILED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, NULL, &IID_ID3D12Resource, (void**)&r)))
        return NULL;
    r->lpVtbl->SetName(r, name);
    return r;
}

/* Called in rsx_live_draw_init right after g.swap (IDXGISwapChain3*) is created. */
static void dlss_post_swapchain(ID3D12Device* dev, ID3D12CommandQueue* q, IDXGISwapChain3* swap,
                                unsigned rw, unsigned rh, unsigned bw, unsigned bh)   /* render size, swap chain size */
{
    if (!s_dlss.sl_on || !s_dlss.dev_set || !dev || !q) return;

    /* Unwrap native swapchain (if proxied) for non-intercepted GetFrameStatistics in ld_pacing_note.
     * slGetNativeInterface returns an AddRef'd pointer, so always Release(raw) after QI. */
    if (swap) {
        void* raw = NULL;
        if (rsx_dlss_sl_get_native_swapchain(swap, &raw) && raw) {
            if (raw != (void*)swap) {
                IDXGISwapChain3* sc3 = NULL;
                if (SUCCEEDED(((IUnknown*)raw)->lpVtbl->QueryInterface((IUnknown*)raw, &IID_IDXGISwapChain3, (void**)&sc3)))
                    s_dlss.native_swap = sc3;
            }
            ((IUnknown*)raw)->lpVtbl->Release((IUnknown*)raw);
        }
    }

    /* ---- DLSS Super Resolution / DLAA ---- */
    /* Use render-res depth & motion vectors (rw x rh) so Streamline enables NVSDK_NGX_DLSS_Feature_Flags_MVLowRes
     * (DLSS's internal depth-aware MV dilation) AND cuts fsr3_cam_motion CS work by 4x on 720p->1440p! */
    unsigned dmv_w = (dlss_wants_sr() || rw <= bw) ? rw : bw;
    unsigned dmv_h = (dlss_wants_sr() || rh <= bh) ? rh : bh;
    /* DLSS makes the picture at its own size; the present pass then fits it to a smaller window, as for SMAA. */
    const unsigned ow = s_dlss.out_w, oh = s_dlss.out_h;

    if (dlss_wants_sr()) {
        if (dlss_fail_test() != 1) {
            const rsx_dlss_mode_t eff = (rw == ow && rh == oh) ? RSX_DLSS_MODE_DLAA
                                      : rsx_dlss_sl_sr_fit_mode(RSX_DLSS_MODE_QUALITY, ow, oh, rw, rh);
            uint32_t opt_w = rw, opt_h = rh;
            (void)rsx_dlss_sl_sr_optimal_size(eff, ow, oh, &opt_w, &opt_h);

            if (rsx_dlss_sl_sr_set_options(eff, s_dlss.sr_preset, ow, oh, /*hdr=*/0)) {
                s_fsr3.dev = dev; s_fsr3.q = q; s_fsr3.w = ow; s_fsr3.h = oh;
                s_fsr3.mv_w = dmv_w; s_fsr3.mv_h = dmv_h;
                s_dlss.dmv_w = dmv_w; s_dlss.dmv_h = dmv_h;
                s_fsr3.cam_on = 1;
                s_fsr3.obj_on = s_dlss.obj_want;
                s_fsr3.native = (eff == RSX_DLSS_MODE_DLAA);
                if (!s_fsr3.depth) s_fsr3.depth = fsr3_tex(dev, dmv_w, dmv_h, DXGI_FORMAT_R32_FLOAT, L"dlss-depth");
                if (!s_fsr3.mv)    s_fsr3.mv    = fsr3_tex(dev, dmv_w, dmv_h, DXGI_FORMAT_R16G16_FLOAT, L"dlss-motion");
                if (!s_fsr3.fence) {
                    dev->lpVtbl->CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&s_fsr3.fence);
                    s_fsr3.ev = CreateEventA(NULL, FALSE, FALSE, NULL);
                }
                D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC rd; memset(&rd, 0, sizeof rd);
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = ow; rd.Height = oh; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
                rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                if (s_fsr3.depth && s_fsr3.mv && s_fsr3.fence && s_fsr3.ev &&
                    SUCCEEDED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void**)&s_fsr3.upout))) {
                    s_fsr3.upout->lpVtbl->SetName(s_fsr3.upout, L"dlss-sr-out");
                    const double ratio = rw ? ((double)ow / (double)rw) : 1.0;
                    int phases = (int)llround(8.0 * ratio * ratio);
                    if (phases < 8) phases = 8;
                    if (phases > 64) phases = 64;
                    s_fsr3.phases = phases;
                    s_fsr3.jit_index = 0;
                    s_dlss.sr_active_mode = eff;
                    s_dlss.sr_on = 1;
                    s_dlss.rs_back = 0;
                    s_fsr3.scale_on = 1;
                    dlss_jitter_set();
                    printf("[dlss] SR on: %ux%u -> %ux%u mode=%s preset=%s (optimal %ux%u, mv=%ux%u, %d jitter phases, objects=%s)\n",
                           rw, rh, ow, oh, dlss_mode_name(eff), dlss_preset_name(s_dlss.sr_preset),
                           (unsigned)opt_w, (unsigned)opt_h, dmv_w, dmv_h, s_fsr3.phases, s_fsr3.obj_on ? "on" : "off");
                    fflush(stdout);
                } else {
                    printf("[dlss] SR disabled: output texture creation unsuccessful\n");
                }
            }
        }
        if (!s_dlss.sr_on) {   /* the launcher's resolution and SMAA, as on a PC without DLSS */
            rw = rw / s_dlss.rs * s_dlss.rs_back; rh = rh / s_dlss.rs * s_dlss.rs_back;
            dmv_w = rw <= bw ? rw : bw; dmv_h = rh <= bh ? rh : bh;
            printf("[dlss] SR did not start: rendering at %ux%u with SMAA\n", rw, rh);
            fflush(stdout);
            if (s_fsr3.depth) { s_fsr3.depth->lpVtbl->Release(s_fsr3.depth); s_fsr3.depth = NULL; }
            if (s_fsr3.mv) { s_fsr3.mv->lpVtbl->Release(s_fsr3.mv); s_fsr3.mv = NULL; }
            s_fsr3.dev = NULL; s_fsr3.cam_on = 0; s_fsr3.obj_on = 0; s_fsr3.native = 0;
            s_fsr3.mv_w = s_fsr3.mv_h = 0; s_dlss.dmv_w = s_dlss.dmv_h = 0;   /* AMD FSR may be switched on later */
            s_dlss.sr_want = 0; s_dlss.lod_bias = 0.0f; s_dlss.smp_bit = 0;
        }
    }

    /* ---- DLSS Frame Generation (2x / 3x / 4x MFG / Auto-Dynamic) ---- */
    if (s_dlss.fg_want && s_dlss.caps.fg_supported) {
        /* Refresh FG caps now that the proxy swapchain exists so fg_max_gen_frames/dyn/vsync reflect live HW! */
        if (rsx_dlss_sl_refresh_fg_caps(&s_dlss.caps)) {
            const rsx_dlss_caps_t* c = &s_dlss.caps;
            printf("[dlss] caps: sr=%d fg=%d (max=%u dyn=%d vsync=%d) reflex=%d (ll=%d) pcl=%d (post-swapchain)\n",
                   c->sr_supported, c->fg_supported, (unsigned)c->fg_max_gen_frames,
                   c->fg_dynamic_avail, c->fg_vsync_avail,
                   c->reflex_supported, c->reflex_low_latency_avail, c->pcl_supported);
            fflush(stdout);
        }
        const uint32_t max_gen = s_dlss.caps.fg_max_gen_frames;
        uint32_t req_gen = 1u;
        if (s_dlss.fg_mode == RSX_DLSS_FG_3X) req_gen = 2u;
        else if (s_dlss.fg_mode == RSX_DLSS_FG_4X) req_gen = 3u;
        else if (s_dlss.fg_mode == RSX_DLSS_FG_AUTO) req_gen = max_gen ? max_gen : 1u;
        if (max_gen > 0 && req_gen > max_gen) req_gen = max_gen;

        s_fsr3.dev = dev; s_fsr3.q = q;
        if (!s_dlss.sr_on) { s_fsr3.w = bw; s_fsr3.h = bh; }   /* with SR: the size of its picture */
        s_fsr3.mv_w = dmv_w; s_fsr3.mv_h = dmv_h;
        s_dlss.dmv_w = dmv_w; s_dlss.dmv_h = dmv_h;
        s_fsr3.cam_on = 1;
        s_fsr3.obj_on = s_dlss.obj_want;
        if (!s_fsr3.depth) s_fsr3.depth = fsr3_tex(dev, dmv_w, dmv_h, DXGI_FORMAT_R32_FLOAT, L"dlss-depth");
        if (!s_fsr3.mv)    s_fsr3.mv    = fsr3_tex(dev, dmv_w, dmv_h, DXGI_FORMAT_R16G16_FLOAT, L"dlss-motion");

        int ok = (s_fsr3.depth != NULL && s_fsr3.mv != NULL);
        for (int i = 0; i < FSR3_LISTS && ok; i++) {
            if (!s_fsr3.alloc[i])
                ok = SUCCEEDED(dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                               &IID_ID3D12CommandAllocator, (void**)&s_fsr3.alloc[i]));
        }
        if (ok && !s_fsr3.list) {
            ok = SUCCEEDED(dev->lpVtbl->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_fsr3.alloc[0],
                           NULL, &IID_ID3D12GraphicsCommandList, (void**)&s_fsr3.list));
            if (ok) s_fsr3.list->lpVtbl->Close(s_fsr3.list);
        }
        if (ok && !s_fsr3.fence)
            ok = SUCCEEDED(dev->lpVtbl->CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&s_fsr3.fence));
        if (ok && !s_fsr3.ev)
            s_fsr3.ev = CreateEventA(NULL, FALSE, FALSE, NULL);

        for (int i = 0; i < DLSS_RING && ok; i++) {
            s_dlss.depth_ring[i]   = dlss_ring_tex(dev, dmv_w, dmv_h, DXGI_FORMAT_R32_FLOAT, L"dlss-fg-depth");
            s_dlss.mv_ring[i]      = dlss_ring_tex(dev, dmv_w, dmv_h, DXGI_FORMAT_R16G16_FLOAT, L"dlss-fg-mv");
            s_dlss.hudless_ring[i] = dlss_ring_tex(dev, bw, bh, DXGI_FORMAT_R8G8B8A8_UNORM, L"dlss-fg-hudless");
            s_dlss.ui_ring[i]      = dlss_ring_tex(dev, bw, bh, DXGI_FORMAT_R8G8B8A8_UNORM, L"dlss-fg-ui");
            if (!s_dlss.depth_ring[i] || !s_dlss.mv_ring[i] || !s_dlss.hudless_ring[i] || !s_dlss.ui_ring[i])
                ok = 0;
        }
        if (ok) {
            s_dlss.ring_w = bw; s_dlss.ring_h = bh;
            s_dlss.fg_num_gen = req_gen;
            s_dlss.fg_on = 1;
            s_fsr3.on = 1;   /* Drives ld_fsr3_scene_draw, ld_fsr3_vel_draw, and s_fgui overlay with 0 hot branches */
            printf("[dlss-fg] on: %ux%u (mv=%ux%u) mode=%s numFramesToGenerate=%u (max=%u dyn=%d vsync=%d objects=%s)\n",
                   bw, bh, dmv_w, dmv_h, dlss_fg_mode_name(s_dlss.fg_mode), (unsigned)s_dlss.fg_num_gen, (unsigned)max_gen,
                   s_dlss.caps.fg_dynamic_avail, s_dlss.caps.fg_vsync_avail, s_fsr3.obj_on ? "on" : "off");
            fflush(stdout);
        } else {
            printf("[dlss-fg] disabled: snapshot ring allocation incomplete\n");
        }
    }

    s_dlss.frame_idx = 0;
    s_dlss.frame_open = 0;
    dlss_ensure_frame_started();
}

/* ---- Exact matrix construction (Streamline row-vector row-major convention) ---- */
static void dlss_mat4_ident(float m[16])
{
    memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static int dlss_mat4_finite(const float m[16])
{
    for (int i = 0; i < 16; i++)
        if (!isfinite(m[i])) return 0;
    return 1;
}

static void dlss_mul4d(const double a[16], const double b[16], double out[16])
{
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            out[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c]
                           + a[r * 4 + 1] * b[1 * 4 + c]
                           + a[r * 4 + 2] * b[2 * 4 + c]
                           + a[r * 4 + 3] * b[3 * 4 + c];
        }
    }
}

/* Apply RSX->D3D12 column-vector viewport affine A (diag a[0..2], col3 b[0..2]) on the left: out = A * m. */
static void dlss_apply_vp_affine(const double a[3], const double b[3], const double m[16], double out[16])
{
    for (int c = 0; c < 4; c++) {
        const double w = m[12 + c];
        out[0 + c]  = a[0] * m[0 + c] + b[0] * w;
        out[4 + c]  = a[1] * m[4 + c] + b[1] * w;
        out[8 + c]  = a[2] * m[8 + c] + b[2] * w;
        out[12 + c] = w;
    }
}

static void dlss_current_vp_affine(double a[3], double b[3])
{
    const double wv = (s_fsr3.hx > 0.0f && s_fsr3.dw > 0) ? ((double)s_fsr3.dw / (double)s_fsr3.hx) : 1280.0;
    const double hv = (s_fsr3.hy > 0.0f && s_fsr3.dh > 0) ? ((double)s_fsr3.dh / (double)s_fsr3.hy) : 720.0;
    const double hw = 0.5 * wv;
    const double hh = 0.5 * hv;
    a[0] = (hw > 0.0) ? ((double)s_fsr3.s[0] / hw) : 1.0;
    b[0] = (hw > 0.0) ? (((double)s_fsr3.t[0] - hw) / hw) : 0.0;
    a[1] = (hh > 0.0) ? (-(double)s_fsr3.s[1] / hh) : 1.0;
    b[1] = (hh > 0.0) ? (-((double)s_fsr3.t[1] - hh) / hh) : 0.0;
    a[2] = (s_fsr3.s[2] != 0.0f) ? (double)s_fsr3.s[2] : 1.0;
    b[2] = (double)s_fsr3.t[2];
}

/* Orthonormalize (fwd, right, up) in double precision so [right, up, fwd] satisfies R^T*R == I (required by ASCD). */
static void dlss_orthonormal_basis(const float in_fwd[3], const float in_right[3], const float in_up[3],
                                   float out_fwd[3], float out_right[3], float out_up[3])
{
    double f[3] = { in_fwd[0], in_fwd[1], in_fwd[2] };
    double fl = sqrt(f[0]*f[0] + f[1]*f[1] + f[2]*f[2]);
    if (!(fl > 1e-8) || !isfinite(fl)) { f[0] = 0.0; f[1] = 0.0; f[2] = 1.0; fl = 1.0; }
    f[0] /= fl; f[1] /= fl; f[2] /= fl;

    double r[3] = { in_right[0], in_right[1], in_right[2] };
    double df = r[0]*f[0] + r[1]*f[1] + r[2]*f[2];
    r[0] -= df * f[0]; r[1] -= df * f[1]; r[2] -= df * f[2];
    double rl = sqrt(r[0]*r[0] + r[1]*r[1] + r[2]*r[2]);
    if (!(rl > 1e-8) || !isfinite(rl)) {
        /* Pick a vector not parallel to f */
        const double ax[3] = { fabs(f[1]) < 0.9 ? 0.0 : 1.0, fabs(f[1]) < 0.9 ? 1.0 : 0.0, 0.0 };
        r[0] = ax[1]*f[2] - ax[2]*f[1];
        r[1] = ax[2]*f[0] - ax[0]*f[2];
        r[2] = ax[0]*f[1] - ax[1]*f[0];
        rl = sqrt(r[0]*r[0] + r[1]*r[1] + r[2]*r[2]);
        if (!(rl > 1e-8)) { r[0] = 1.0; r[1] = 0.0; r[2] = 0.0; rl = 1.0; }
    }
    r[0] /= rl; r[1] /= rl; r[2] /= rl;

    /* Compute u = cross(f, r) and keep sign consistent with in_up if in_up is valid. */
    double u[3] = {
        f[1]*r[2] - f[2]*r[1],
        f[2]*r[0] - f[0]*r[2],
        f[0]*r[1] - f[1]*r[0],
    };
    const double dot_u = u[0]*in_up[0] + u[1]*in_up[1] + u[2]*in_up[2];
    if (dot_u < -1e-6) { u[0] = -u[0]; u[1] = -u[1]; u[2] = -u[2]; }
    double ul = sqrt(u[0]*u[0] + u[1]*u[1] + u[2]*u[2]);
    if (!(ul > 1e-8)) { u[0] = 0.0; u[1] = 1.0; u[2] = 0.0; ul = 1.0; }
    u[0] /= ul; u[1] /= ul; u[2] /= ul;

    for (int i = 0; i < 3; i++) {
        out_fwd[i]   = (float)f[i];
        out_right[i] = (float)r[i];
        out_up[i]    = (float)u[i];
    }
}

/* Populate and submit sl::Constants ONCE per frame_idx. */
static void dlss_push_constants(int reset, int have_scene)
{
    if (!s_dlss.sl_on || !s_dlss.dev_set) return;
    if (s_dlss.consts_valid && s_dlss.consts_frame == s_dlss.frame_idx) return;

    rsx_dlss_constants_t c;
    memset(&c, 0, sizeof c);
    c.frame_index = s_dlss.frame_idx;
    c.depth_inverted = 0;       /* D3D12 depth: near=0, far=1 */
    c.cam_motion_included = 1;  /* fsr3_cam_motion writes full camera + moving-object MVs */
    c.reset = (reset || !have_scene) ? 1 : 0;

    const unsigned mw = s_dlss.dmv_w ? s_dlss.dmv_w : s_fsr3.w;
    const unsigned mh = s_dlss.dmv_h ? s_dlss.dmv_h : s_fsr3.h;
    c.mvec_scale_x = mw > 0 ? (1.0f / (float)mw) : 1.0f;
    c.mvec_scale_y = mh > 0 ? (1.0f / (float)mh) : 1.0f;
    /* The scene is moved by +j pixels (right, down; ld_draw's xf[4], xf[5]). DLSS wants the jitter in the motion
     * vectors' directions (guide 3.7.3), which are the same, so +j, as for FSR. */
    c.jitter_x = (s_dlss.sr_on && have_scene) ? s_fsr3.cap_jx : 0.0f;
    c.jitter_y = (s_dlss.sr_on && have_scene) ? s_fsr3.cap_jy : 0.0f;

    float near_p = (have_scene && isfinite(s_fsr3.near_) && s_fsr3.near_ > 1e-4f) ? s_fsr3.near_ : 0.25f;
    float far_p  = (have_scene && isfinite(s_fsr3.far_)  && s_fsr3.far_ > near_p + 1e-3f) ? s_fsr3.far_ : 4000.0f;
    if (far_p > 1e6f) far_p = 1e6f;
    float fovy   = (have_scene && isfinite(s_fsr3.fovy) && s_fsr3.fovy > 0.05f && s_fsr3.fovy < 3.0f) ? s_fsr3.fovy : 0.9f;
    float aspect = (s_fsr3.dw > 0 && s_fsr3.dh > 0)
                 ? ((float)s_fsr3.dw / (float)s_fsr3.dh)
                 : (s_fsr3.h > 0 ? ((float)s_fsr3.w / (float)s_fsr3.h) : (16.0f / 9.0f));
    if (!isfinite(aspect) || aspect <= 0.1f || aspect > 10.0f) aspect = 16.0f / 9.0f;

    c.cam_near   = near_p;
    c.cam_far    = far_p;
    c.cam_fovy   = fovy;
    c.cam_aspect = aspect;

    if (have_scene) {
        for (int i = 0; i < 3; i++)
            c.cam_pos[i] = isfinite(s_fsr3.pos[i]) ? s_fsr3.pos[i] : 0.0f;
        dlss_orthonormal_basis(s_fsr3.fwd, s_fsr3.right, s_fsr3.up, c.cam_fwd, c.cam_right, c.cam_up);
    } else {
        c.cam_right[0] = 1.0f; c.cam_up[1] = 1.0f; c.cam_fwd[2] = 1.0f;
    }

    /* Jitter-free D3D LH [0,1] row-vector view_to_clip and its exact analytic inverse clip_to_view. */
    const double fy = 1.0 / tan((double)fovy * 0.5);
    const double fx = fy / (double)aspect;
    const double q  = (double)far_p / ((double)far_p - (double)near_p);
    c.view_to_clip[0]  = (float)fx;
    c.view_to_clip[5]  = (float)fy;
    c.view_to_clip[10] = (float)q;
    c.view_to_clip[11] = 1.0f;
    c.view_to_clip[14] = (float)(-(double)near_p * q);

    c.clip_to_view[0]  = (float)(1.0 / fx);
    c.clip_to_view[5]  = (float)(1.0 / fy);
    c.clip_to_view[11] = (float)(-1.0 / ((double)near_p * q));
    c.clip_to_view[14] = 1.0f;
    c.clip_to_view[15] = (float)(1.0 / (double)near_p);

    /* clip_to_prev_clip & prev_clip_to_clip in Streamline's row-vector convention:
     *   C_col     = (A_prev * mprev) * inv(A_cur * m)
     *   C_row     = transpose(C_col)
     *   C_inv_row = transpose((A_cur * m) * inv(A_prev * mprev)) */
    dlss_mat4_ident(c.clip_to_prev_clip);
    dlss_mat4_ident(c.prev_clip_to_clip);
    if (have_scene && !c.reset && s_fsr3.have_prev && s_dlss.have_prev_vp) {
        double a_cur[3], b_cur[3];
        dlss_current_vp_affine(a_cur, b_cur);
        double m_cur[16], m_prev[16], inv_cur[16], inv_prev[16], c_col[16], ci_col[16];
        dlss_apply_vp_affine(a_cur, b_cur, s_fsr3.m, m_cur);
        dlss_apply_vp_affine(s_dlss.prev_a, s_dlss.prev_b, s_fsr3.mprev, m_prev);
        if (fsr3_inv4(m_cur, inv_cur) && fsr3_inv4(m_prev, inv_prev)) {
            dlss_mul4d(m_prev, inv_cur, c_col);
            dlss_mul4d(m_cur, inv_prev, ci_col);
            float c_row[16], ci_row[16];
            for (int r = 0; r < 4; r++) {
                for (int col = 0; col < 4; col++) {
                    c_row[r * 4 + col]  = (float)c_col[col * 4 + r];
                    ci_row[r * 4 + col] = (float)ci_col[col * 4 + r];
                }
            }
            if (dlss_mat4_finite(c_row) && dlss_mat4_finite(ci_row)) {
                memcpy(c.clip_to_prev_clip, c_row, sizeof c_row);
                memcpy(c.prev_clip_to_clip, ci_row, sizeof ci_row);
            }
        }
    }

    if (!dlss_mat4_finite(c.view_to_clip) || !dlss_mat4_finite(c.clip_to_view)) {
        dlss_mat4_ident(c.view_to_clip);
        dlss_mat4_ident(c.clip_to_view);
    }

    (void)rsx_dlss_sl_set_constants(&c);
    s_dlss.consts_frame = s_dlss.frame_idx;
    s_dlss.consts_valid = 1;
}

/* Copy s_fsr3.depth & s_fsr3.mv (both in NON_PIXEL_SHADER_RESOURCE) into FG snapshot ring slot. */
static void dlss_copy_dmv_to_ring(ID3D12GraphicsCommandList* l, unsigned slot)
{
    if (!s_dlss.fg_on || !s_dlss.depth_ring[slot] || !s_dlss.mv_ring[slot]) return;
    D3D12_RESOURCE_BARRIER b[4];
    memset(b, 0, sizeof b);
    for (int i = 0; i < 4; i++) {
        b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[i].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    b[0].Transition.pResource = s_fsr3.depth;            b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.pResource = s_fsr3.mv;               b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[2].Transition.pResource = s_dlss.depth_ring[slot]; b[2].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    b[3].Transition.pResource = s_dlss.mv_ring[slot];    b[3].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    l->lpVtbl->ResourceBarrier(l, 4, b);

    l->lpVtbl->CopyResource(l, s_dlss.depth_ring[slot], s_fsr3.depth);
    l->lpVtbl->CopyResource(l, s_dlss.mv_ring[slot], s_fsr3.mv);

    for (int i = 0; i < 4; i++) {
        b[i].Transition.StateBefore = b[i].Transition.StateAfter;
        b[i].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    l->lpVtbl->ResourceBarrier(l, 4, b);
    s_dlss.dmv_ring_frame = s_dlss.frame_idx;
    s_dlss.dmv_ring_valid = 1;
}

/* Called from fsr3_upscale() when s_dlss.sr_on == 1. */
static int dlss_sr_upscale(ID3D12GraphicsCommandList* l, ID3D12Resource* src, unsigned sw, unsigned sh)
{
    if (!s_dlss.sr_on || !s_fsr3.have || !s_fsr3.rawdepth || !s_fsr3.pso) {
        s_dlss.sr_win_skip++; s_fsr3.up_prev_ok = 0;
        return 0;
    }
    if (sw != s_fsr3.dw || sh != s_fsr3.dh || sw > s_fsr3.w || sh > s_fsr3.h) {
        s_dlss.sr_win_skip++; s_fsr3.up_prev_ok = 0;
        return 0;
    }

    dlss_ensure_frame_started();
    const int reset = fsr3_frame_camera() || !s_fsr3.up_prev_ok;
    fsr3_cam_motion(l);
    s_fsr3.mv_stamp = s_fsr3.frame_id + 1u;

    if (s_dlss.fg_on)
        dlss_copy_dmv_to_ring(l, s_dlss.frame_idx % DLSS_RING);

    dlss_push_constants(reset, /*have_scene=*/1);

    D3D12_RESOURCE_BARRIER b;
    memset(&b, 0, sizeof b);
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.pResource = src;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    l->lpVtbl->ResourceBarrier(l, 1, &b);

    rsx_dlss_sr_eval_t ev;
    memset(&ev, 0, sizeof ev);
    ev.color_in        = src;
    ev.color_in_state  = (uint32_t)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ev.in_w            = sw;
    ev.in_h            = sh;
    ev.color_out       = s_fsr3.upout;
    ev.color_out_state = (uint32_t)D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ev.out_w           = s_fsr3.w;
    ev.out_h           = s_fsr3.h;
    ev.depth           = s_fsr3.rawdepth;
    ev.depth_state     = (uint32_t)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ev.depth_w         = s_fsr3.dw;
    ev.depth_h         = s_fsr3.dh;
    ev.mv              = s_fsr3.mv;
    ev.mv_state        = (uint32_t)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ev.mv_w            = s_dlss.dmv_w ? s_dlss.dmv_w : s_fsr3.w;
    ev.mv_h            = s_dlss.dmv_h ? s_dlss.dmv_h : s_fsr3.h;
    ev.frame_index     = s_dlss.frame_idx;
    ev.valid_until_present = 0;

    const int ok = rsx_dlss_sl_sr_eval(l, &ev) && !(dlss_fail_test() == 2 && s_dlss.sr_tot >= 600u);

    b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    l->lpVtbl->ResourceBarrier(l, 1, &b);

    if (!ok) {
        if (s_dlss.sr_fails++ < 8) printf("[dlss] SR evaluate returned 0 (frame %u)\n", (unsigned)s_dlss.frame_idx);
        s_dlss.sr_win_skip++;
        s_fsr3.up_prev_ok = 0;
        if (++s_dlss.sr_bad >= 60u) {   /* no jittered, unfinished picture for a whole session */
            s_dlss.sr_on = 0; s_fsr3.scale_on = 0; s_dlss.lod_bias = 0.0f; s_dlss.smp_bit = 0; s_dlss.sr_stopped = 1;
            printf("[dlss] SR stopped: 60 frames failed in a row; %ux%u with SMAA until the game is started again\n", sw, sh);
            fflush(stdout);
        }
        return 0;
    }
    s_dlss.sr_bad = 0;

    b.Transition.pResource = s_fsr3.upout;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    l->lpVtbl->ResourceBarrier(l, 1, &b);

    s_fsr3.up_prev_ok = 1;
    s_dlss.sr_win_ok++;
    s_dlss.sr_tot++;
    s_fsr3.tot_up++;
    return 1;
}

/* Frame generation rests while the window is minimized or its size changes: NVIDIA's guide asks for it (Present can block then). */
static int dlss_window_steady(void)
{
    if (!s_dlss.hwnd) return 1;
    if (!IsWindow(s_dlss.hwnd)) return 0;
    RECT r;
    if (IsIconic(s_dlss.hwnd) || !GetClientRect(s_dlss.hwnd, &r) || r.right <= 0 || r.bottom <= 0) { s_dlss.win_hold = 30; return 0; }
    if (r.right != s_dlss.cw || r.bottom != s_dlss.ch) {
        if (s_dlss.cw) s_dlss.win_hold = 30;
        s_dlss.cw = r.right; s_dlss.ch = r.bottom;
    }
    if (s_dlss.win_hold) { s_dlss.win_hold--; return 0; }
    return 1;
}

static void dlss_on_frame_end(void)
{
    if (s_fsr3.cam_on && s_fsr3.have) {
        dlss_current_vp_affine(s_dlss.prev_a, s_dlss.prev_b);
        s_dlss.have_prev_vp = 1;
    } else {
        s_dlss.have_prev_vp = 0;
    }

    if (s_dlss.sr_on && !s_dlss.fg_on) {
        const unsigned long long now = fsr3_now_us();
        if (!s_dlss.sr_win_us) s_dlss.sr_win_us = now;
        else if (now - s_dlss.sr_win_us >= (s_dlss.sr_logged ? 10000000ull : 5000000ull) &&
                 (s_dlss.sr_win_ok > 0 || now - s_dlss.sr_win_us >= 10000000ull)) {
            printf("[dlss] SR: upscaled=%u skipped=%u (sr_frames=%llu) phases=%d vel_draws=%u (noreuse=%u skipped=%u)\n",
                   s_dlss.sr_win_ok, s_dlss.sr_win_skip, s_dlss.sr_tot, s_fsr3.phases,
                   s_fsr3.win_vel_draws, s_fsr3.win_vel_noreuse, s_fsr3.win_vel_skip);
            fflush(stdout);
            s_dlss.sr_win_ok = s_dlss.sr_win_skip = 0;
            s_fsr3.win_vel_draws = s_fsr3.win_vel_skip = s_fsr3.win_vel_noreuse = 0;
            s_dlss.sr_win_us = now;
            s_dlss.sr_logged = 1;
        }
    }
}

static void dlss_on_frame_held(void)
{
    /* If slSetConstants was already committed for frame_idx (e.g., SR ran before LD_PSO_LOAD_HOLD dropped Present),
     * advance frame_idx so the next frame does not hit eErrorDuplicatedConstants with stale jitter/reset! */
    if (s_dlss.consts_valid) {
        s_dlss.frame_idx++;
        s_dlss.frame_open = 0;
    }
    s_dlss.consts_valid = 0;
    s_dlss.dmv_ring_valid = 0;
    s_dlss.ui_ring_valid = 0;
    s_dlss.have_prev_vp = 0;
}

/* Standalone Reflex PCL pre-present markers (when DLSS_MODE=0 and DLSS_FG=0). */
static void dlss_reflex_before_present(void)
{
    if (!s_dlss.sl_on || !s_dlss.dev_set) return;
    dlss_ensure_frame_started();
    if (s_dlss.caps.pcl_supported) {
        rsx_dlss_sl_pcl_marker(RSX_PCL_SIM_END, s_dlss.frame_idx);
        rsx_dlss_sl_pcl_marker(RSX_PCL_RENDER_END, s_dlss.frame_idx);
        rsx_dlss_sl_pcl_marker(RSX_PCL_PRESENT_START, s_dlss.frame_idx);
    }
}

/* Called from fsr3_fg_before_present(game) when s_dlss.sr_on || s_dlss.fg_on. */
static void dlss_before_present(int game)
{
    dlss_ensure_frame_started();

    if (!s_dlss.fg_on) {
        if (s_dlss.sr_on) {
            s_fsr3.frame_id++;
            fsr3_frame_end();
        }
        dlss_reflex_before_present();
        return;
    }

    const unsigned long long now = fsr3_now_us();
    const int win_ok = dlss_window_steady();
    const int enable = win_ok ? fsr3_fg_decide(game) : 0;
    s_fsr3.ui_res = NULL;

    int reset = !s_fsr3.was_enabled;
    if (enable && s_fsr3.cam_on) {
        if (fsr3_frame_camera()) { reset = 1; s_dlss.fg_win_cuts++; }
        s_dlss.fg_win_scene++;
    }
    s_fsr3.frame_id++;

    const unsigned slot = s_dlss.frame_idx % DLSS_RING;
    if (enable && (!s_dlss.dmv_ring_valid || s_dlss.dmv_ring_frame != s_dlss.frame_idx)) {
        /* SR did not run fsr3_cam_motion on this frame: run it on the dedicated FG list now. */
        const unsigned ai = s_fsr3.ai;
        s_fsr3.ai = (s_fsr3.ai + 1u) % FSR3_LISTS;
        if (s_fsr3.fv[ai] && s_fsr3.fence->lpVtbl->GetCompletedValue(s_fsr3.fence) < s_fsr3.fv[ai]) {
            s_fsr3.fence->lpVtbl->SetEventOnCompletion(s_fsr3.fence, s_fsr3.fv[ai], s_fsr3.ev);
            WaitForSingleObject(s_fsr3.ev, 2000);
        }
        s_fsr3.alloc[ai]->lpVtbl->Reset(s_fsr3.alloc[ai]);
        s_fsr3.list->lpVtbl->Reset(s_fsr3.list, s_fsr3.alloc[ai], NULL);
        fsr3_cam_motion(s_fsr3.list);
        dlss_copy_dmv_to_ring(s_fsr3.list, slot);
        s_fsr3.list->lpVtbl->Close(s_fsr3.list);
        ID3D12CommandList* cl = (ID3D12CommandList*)s_fsr3.list;
        s_fsr3.q->lpVtbl->ExecuteCommandLists(s_fsr3.q, 1, &cl);
        s_fsr3.fv[ai] = ++s_fsr3.fnext;
        s_fsr3.q->lpVtbl->Signal(s_fsr3.q, s_fsr3.fence, s_fsr3.fv[ai]);
    }

    if (!s_dlss.consts_valid || s_dlss.consts_frame != s_dlss.frame_idx)
        dlss_push_constants(reset, enable && s_fsr3.have);

    const int have_ui = enable && s_dlss.ui_ring_valid && s_dlss.ui_ring_frame == s_dlss.frame_idx &&
                        s_dlss.hudless_ring[slot] && s_dlss.ui_ring[slot];

    rsx_dlss_fg_frame_t fg;
    memset(&fg, 0, sizeof fg);
    fg.enable             = enable;
    fg.fg_mode            = s_dlss.fg_mode;
    fg.dynamic_target_fps = s_dlss.fg_dyn_fps;
    fg.frame_index        = s_dlss.frame_idx;
    fg.num_backbuffers    = 3u;   /* LD_SWAP_BUFFERS */
    fg.color_w            = s_dlss.ring_w;   /* the swap chain's */
    fg.color_h            = s_dlss.ring_h;
    fg.color_fmt          = (uint32_t)DXGI_FORMAT_R8G8B8A8_UNORM;
    if (enable && s_dlss.dmv_ring_valid && s_dlss.dmv_ring_frame == s_dlss.frame_idx) {
        const unsigned mw = s_dlss.dmv_w ? s_dlss.dmv_w : s_dlss.ring_w;
        const unsigned mh = s_dlss.dmv_h ? s_dlss.dmv_h : s_dlss.ring_h;
        fg.depth       = s_dlss.depth_ring[slot];
        fg.depth_state = (uint32_t)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        fg.depth_w     = mw;
        fg.depth_h     = mh;
        fg.depth_fmt   = (uint32_t)DXGI_FORMAT_R32_FLOAT;
        fg.mv          = s_dlss.mv_ring[slot];
        fg.mv_state    = (uint32_t)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        fg.mv_w        = mw;
        fg.mv_h        = mh;
        fg.mv_fmt      = (uint32_t)DXGI_FORMAT_R16G16_FLOAT;
    }
    if (have_ui) {
        fg.hudless       = s_dlss.hudless_ring[slot];
        fg.hudless_state = (uint32_t)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        fg.hudless_w     = s_dlss.ring_w;
        fg.hudless_h     = s_dlss.ring_h;
        fg.hudless_fmt   = (uint32_t)DXGI_FORMAT_R8G8B8A8_UNORM;
        fg.ui_color      = s_dlss.ui_ring[slot];
        fg.ui_state      = (uint32_t)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        fg.ui_w          = s_dlss.ring_w;
        fg.ui_h          = s_dlss.ring_h;
        fg.ui_fmt        = (uint32_t)DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    uint32_t pres = 0, fg_st = 0;
    fg.out_frames_presented = &pres;
    fg.out_fg_status        = &fg_st;

    if (!rsx_dlss_sl_fg_frame(&fg) && s_dlss.fg_fails++ < 8)
        printf("[dlss-fg] sl_fg_frame returned 0 (frame %u)\n", (unsigned)s_dlss.frame_idx);

    s_dlss.fg_last_status = fg_st;
    if (enable) {
        s_dlss.fg_win_en++;
        s_fsr3.tot_gen++;
        if (fg_st != 0 && s_dlss.fg_status_warned++ < 8)
            printf("[dlss-fg] status warning: DLSSGStatus=%u (frame %u)\n", (unsigned)fg_st, (unsigned)s_dlss.frame_idx);
    } else {
        s_dlss.fg_win_off++;
        s_fsr3.tot_off++;
    }
    s_dlss.fg_win_pres += pres;
    if (pres > 1u) s_dlss.fg_win_gen += (pres - 1u);
    s_dlss.fg_win_game++;
    s_fsr3.was_enabled = enable;

    fsr3_frame_end();

    if (s_dlss.caps.pcl_supported) {
        rsx_dlss_sl_pcl_marker(RSX_PCL_SIM_END, s_dlss.frame_idx);
        rsx_dlss_sl_pcl_marker(RSX_PCL_RENDER_END, s_dlss.frame_idx);
        rsx_dlss_sl_pcl_marker(RSX_PCL_PRESENT_START, s_dlss.frame_idx);
    }

    if (!s_dlss.fg_win_us) s_dlss.fg_win_us = now;
    else if (now - s_dlss.fg_win_us >= (s_dlss.fg_logged ? 10000000ull : 5000000ull) &&
             (s_dlss.fg_win_en > 0 || now - s_dlss.fg_win_us >= 10000000ull)) {
        const double sec = (double)(now - s_dlss.fg_win_us) / 1e6;
        const unsigned gen_out = s_dlss.fg_win_gen;
        const unsigned pres_out = s_dlss.fg_win_pres ? s_dlss.fg_win_pres : s_dlss.fg_win_game;
        printf("[dlss-fg] %.1f game fps (en=%u off=%u gen=%u pres=%u scene=%u cuts=%u) -> ~%.1f shown fps; "
               "DLSSGStatus=%u numFramesToGenerate=%u; sr_frames=%llu; vel_draws=%u (noreuse=%u skipped=%u)\n",
               (double)s_dlss.fg_win_game / sec, s_dlss.fg_win_en, s_dlss.fg_win_off,
               gen_out, pres_out, s_dlss.fg_win_scene, s_dlss.fg_win_cuts,
               (double)pres_out / sec, (unsigned)s_dlss.fg_last_status, (unsigned)s_dlss.fg_num_gen,
               s_dlss.sr_tot, s_fsr3.win_vel_draws, s_fsr3.win_vel_noreuse, s_fsr3.win_vel_skip);
        fflush(stdout);
        s_dlss.fg_win_game = s_dlss.fg_win_en = s_dlss.fg_win_gen = s_dlss.fg_win_off = 0;
        s_dlss.fg_win_pres = s_dlss.fg_win_scene = s_dlss.fg_win_cuts = 0;
        s_dlss.sr_win_ok = s_dlss.sr_win_skip = 0;
        s_fsr3.win_vel_draws = s_fsr3.win_vel_skip = s_fsr3.win_vel_noreuse = 0;
        s_dlss.fg_win_us = now;
        s_dlss.fg_logged = 1;
    }
}

/* Called once per frame right after Present via cellGcmSys.c::cellGcm_pace_after_present(). */
void rsx_dlss_reflex_frame_tick(void)
{
    if (!s_dlss.sl_on || !s_dlss.dev_set) return;

    s_dlss.frame_idx++;
    s_dlss.consts_valid = 0;
    s_dlss.dmv_ring_valid = 0;
    s_dlss.ui_ring_valid = 0;

    if (s_dlss.caps.reflex_supported)
        rsx_dlss_sl_reflex_sleep(s_dlss.frame_idx);
    if (s_dlss.caps.pcl_supported) {
        rsx_dlss_sl_pcl_marker(RSX_PCL_SIM_START, s_dlss.frame_idx);
        rsx_dlss_sl_pcl_marker(RSX_PCL_RENDER_START, s_dlss.frame_idx);
    }
    s_dlss.frame_open = 1;

    const unsigned long long now = fsr3_now_us();
    if (!s_dlss.reflex_win_us) {
        s_dlss.reflex_win_us = now;
    } else if (now - s_dlss.reflex_win_us >= (s_dlss.reflex_logged ? 10000000ull : 5000000ull)) {
        float sim_ms = 0.0f, ren_ms = 0.0f, pres_ms = 0.0f, gpu_ms = 0.0f, tot_ms = 0.0f;
        if (s_dlss.caps.reflex_supported &&
            rsx_dlss_sl_reflex_get_latency(&sim_ms, &ren_ms, &pres_ms, &gpu_ms, &tot_ms)) {
            printf("[dlss-reflex] mode=%s sim=%.2fms render=%.2fms present=%.2fms gpu=%.2fms total=%.2fms (frame=%u)\n",
                   dlss_reflex_mode_name(s_dlss.reflex_mode), sim_ms, ren_ms, pres_ms, gpu_ms, tot_ms,
                   (unsigned)s_dlss.frame_idx);
            fflush(stdout);
            s_dlss.reflex_win_us = now;
            s_dlss.reflex_logged = 1;
        } else if (now - s_dlss.reflex_win_us >= 10000000ull) {
            printf("[dlss-reflex] mode=%s lowLatencyAvailable=%d (frame=%u, latency report warming)\n",
                   dlss_reflex_mode_name(s_dlss.reflex_mode), s_dlss.caps.reflex_low_latency_avail,
                   (unsigned)s_dlss.frame_idx);
            fflush(stdout);
            s_dlss.reflex_win_us = now;
            s_dlss.reflex_logged = 1;
        }
    }
}

/* Clean Streamline teardown (called from rsx_live_draw_shutdown after ld_flush(LD_FLUSH_SHUTDOWN)).
 * Drains the command queue, clears FG tags, releases ring/backbuffer/proxy swapchain BEFORE rsx_dlss_sl_shutdown()
 * (so eIDXGISwapChain_Destroyed fires while sl.dlss_g.dll is still loaded!), keeping g.dev alive until after. */
static void dlss_shutdown(ID3D12CommandQueue* q, ID3D12Resource** backbufs, unsigned n_backbufs, IDXGISwapChain3** p_swap)
{
    if (!s_dlss.sl_on) return;
    if (s_fsr3.fence && s_fsr3.ev && q) {
        const unsigned long long fv = ++s_fsr3.fnext;
        if (SUCCEEDED(q->lpVtbl->Signal(q, s_fsr3.fence, fv)) &&
            s_fsr3.fence->lpVtbl->GetCompletedValue(s_fsr3.fence) < fv) {
            s_fsr3.fence->lpVtbl->SetEventOnCompletion(s_fsr3.fence, fv, s_fsr3.ev);
            WaitForSingleObject(s_fsr3.ev, 3000);
        }
    }
    if (s_dlss.fg_on) {
        /* Clear FG tags & turn mode off before releasing ring textures */
        rsx_dlss_fg_frame_t off;
        memset(&off, 0, sizeof off);
        off.enable = 0;
        off.fg_mode = RSX_DLSS_FG_OFF;
        off.frame_index = s_dlss.frame_idx;
        off.num_backbuffers = n_backbufs ? n_backbufs : 3u;
        off.color_w = s_dlss.ring_w;
        off.color_h = s_dlss.ring_h;
        off.color_fmt = (uint32_t)DXGI_FORMAT_R8G8B8A8_UNORM;
        (void)rsx_dlss_sl_fg_frame(&off);
    }
    for (int i = 0; i < DLSS_RING; i++) {
        if (s_dlss.depth_ring[i])   { s_dlss.depth_ring[i]->lpVtbl->Release(s_dlss.depth_ring[i]);     s_dlss.depth_ring[i] = NULL; }
        if (s_dlss.mv_ring[i])      { s_dlss.mv_ring[i]->lpVtbl->Release(s_dlss.mv_ring[i]);           s_dlss.mv_ring[i] = NULL; }
        if (s_dlss.hudless_ring[i]) { s_dlss.hudless_ring[i]->lpVtbl->Release(s_dlss.hudless_ring[i]); s_dlss.hudless_ring[i] = NULL; }
        if (s_dlss.ui_ring[i])      { s_dlss.ui_ring[i]->lpVtbl->Release(s_dlss.ui_ring[i]);           s_dlss.ui_ring[i] = NULL; }
    }
    if (s_dlss.ui_blend_pso) { s_dlss.ui_blend_pso->lpVtbl->Release(s_dlss.ui_blend_pso); s_dlss.ui_blend_pso = NULL; }
    if (s_dlss.native_swap)  { s_dlss.native_swap->lpVtbl->Release(s_dlss.native_swap);   s_dlss.native_swap = NULL; }
    if (s_dlss.sr_on || s_dlss.fg_on) {
        if (s_fsr3.upout) { s_fsr3.upout->lpVtbl->Release(s_fsr3.upout); s_fsr3.upout = NULL; }
        s_fsr3.on = 0;
        s_fsr3.scale_on = 0;
    }
    /* Release swapchain backbuffers and Streamline proxy swapchain BEFORE slShutdown() so sl.dlss_g.dll is
     * still loaded when eIDXGISwapChain_Destroyed tears down the DLSS-G swapchain proxy. */
    if (backbufs) {
        for (unsigned i = 0; i < n_backbufs; i++) {
            if (backbufs[i]) { backbufs[i]->lpVtbl->Release(backbufs[i]); backbufs[i] = NULL; }
        }
    }
    if (p_swap && *p_swap) {
        (*p_swap)->lpVtbl->Release(*p_swap);
        *p_swap = NULL;
    }
    rsx_dlss_sl_shutdown();
    s_dlss.sl_on = 0;
    s_dlss.dev_set = 0;
    s_dlss.sr_on = 0;
    s_dlss.fg_on = 0;
    s_dlss.reflex_on = 0;
    s_dlss.frame_open = 0;
    s_dlss.hwnd = NULL;
}

#endif /* RSX_DLSS_H */
