/*
 * FPDYN v2 Prebuilder + GPU Driver Warmer (rsx_fp_prebuild.inc, 2026-12-17).
 *
 * Reads fpdyn_programs_v2.bin ("FPL2": 'V' vertex programs + 'F' fragment programs)
 * or legacy fpdyn_programs_v1.bin ("FPL1": 'F' only) extracted from the player's own disc:
 *
 *  Phase 1 (DXC compile, parallel threads, BELOW_NORMAL priority):
 *    - Every 'V' -> rsx_vp_decompile_compact_ex (exact input_mask) + full16 fallback,
 *      compiled with ld_vs_strict() (and strict=1 on NVIDIA for STRICT-SEL draws) into
 *      RSX_SHADER_CACHE_DIR (byte-identical to ld_shader_get).
 *    - Every 'F' -> lean rsx_fp_decompile_dyn(alpha_on=0) for all FPs (zero discard,
 *      preserves Hardware Early-Z) + alpha_on=1 for non-MRT FPs (covers 96.3% of all
 *      alpha-test draws for only +7% shaders), compiled via DXC into RSX_SHADER_CACHE_DIR.
 *
 *  Phase 2 (GPU driver warmup, unless LD_FP_PREBUILD_WARM=0):
 *    - Opens a headless D3D12 device (no window, no save, no guest).
 *    - Calls CreateGraphicsPipelineState with minimal dummy state ONCE per unique VS
 *      and ONCE per unique PS (immediately releasing each PSO), populating the GPU
 *      driver's per-stage shader cache so brand-new unrecorded areas create real PSOs
 *      in ~0.5-1 ms instead of 20-70 ms (measured 18-40x speedup on RTX 5080).
 *    - Atomically writes <cache_dir>\fpdyn_warmed_v2.bin stamped with
 *      (RSX_FP_DYN_FORM, VendorId, DeviceId, DriverVersion, list_hash, n_vs, n_ps).
 */

typedef struct {
    u32 magic;       /* 'FPW2' = 0x32575046 */
    u32 form;        /* RSX_FP_DYN_FORM (2) */
    u32 vendor;
    u32 device;
    u64 driver_ver;
    u64 list_hash;
    u32 n_vs;
    u32 n_ps;
} ld_fpw_stamp_t;
#define LD_FPW_MAGIC 0x32575046u

static u32 g_ld_gpu_device;
static u64 g_ld_gpu_driver;
static volatile LONG g_ld_fpw_ok = -1;   /* -1 unchecked, 0 not warmed/mismatch, 1 warmed for this GPU+driver */

static int ld_fpw_path(char out[MAX_PATH])
{
    if (!shader_disk_cache_prepare()) return 0;
    const int n = snprintf(out, MAX_PATH, "%s\\fpdyn_warmed_v2.bin", g_ld_shader_disk_dir);
    return n > 0 && n < MAX_PATH;
}

static int ld_fpw_read(ld_fpw_stamp_t* st)
{
    char p[MAX_PATH];
    if (!ld_fpw_path(p)) return 0;
    FILE* f = fopen(p, "rb");
    if (!f) return 0;
    const int ok = fread(st, sizeof *st, 1, f) == 1 && st->magic == LD_FPW_MAGIC && st->form == 2u;
    fclose(f);
    return ok;
}

static int ld_fpw_write(const ld_fpw_stamp_t* st)
{
    char p[MAX_PATH], tmp[MAX_PATH];
    if (!ld_fpw_path(p)) return 0;
    snprintf(tmp, sizeof tmp, "%s.tmp.%lu", p, (unsigned long)GetCurrentProcessId());
    FILE* f = fopen(tmp, "wb");
    if (!f) return 0;
    const int ok = fwrite(st, sizeof *st, 1, f) == 1 && fflush(f) == 0;
    fclose(f);
    if (!ok || !MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileA(tmp);
        return 0;
    }
    return 1;
}

static int ld_fpw_check(void)
{
    LONG v = InterlockedCompareExchange(&g_ld_fpw_ok, 0, 0);
    if (v >= 0) return (int)v;
    ld_fpw_stamp_t st;
    int ok = 0;
    if (g_ld_gpu_vendor && ld_fpw_read(&st)) {
        ok = st.vendor == g_ld_gpu_vendor && st.device == g_ld_gpu_device &&
             st.driver_ver == g_ld_gpu_driver && st.n_ps > 0;
        if (!ok)
            fprintf(stderr, "[fpdyn] prebuilt shader warmup stamp mismatch (GPU/driver changed: need re-warm)\n");
        else
            fprintf(stderr, "[fpdyn] prebuilt shaders warmed for this GPU+driver (%u VS, %u PS)\n", st.n_vs, st.n_ps);
    }
    InterlockedExchange(&g_ld_fpw_ok, ok ? 1 : 0);
    return ok;
}

typedef struct { u64 disk_hash; u32 text_len; u16 input_mask; u8 pad[2]; } ld_fpb_vs_item;
typedef struct { u64 disk_hash; u32 text_len; u8 nrt; u8 has_depth; u8 pad[2]; } ld_fpb_ps_item;

static struct {
    u8* buf; size_t size, pos;
    int format;   /* 0 raw texts, 1 FPL1, 2 FPL2 */
    u64 list_hash;
    SRWLOCK lock;
    volatile LONG64 done, skipped, failed, vs_failed, ps_failed, refused, live, prog_cnt;
    volatile LONG64 vs_done, vs_skipped, ps_done, ps_skipped;
    u64 t0;
    int only;
    HANDLE all_done;
    u64* claimed; u32 claimed_cap;
    /* Warmup lists collected during Phase 1 */
    ld_fpb_vs_item* vs_warm; u32 vs_warm_n, vs_warm_cap;
    ld_fpb_ps_item* ps_warm; u32 ps_warm_n, ps_warm_cap;
    /* Phase 2 headless D3D12 state */
    ID3D12Device* dev;
    ID3D12RootSignature* rs_x;
    ID3D12RootSignature* rs_u;
    ID3D12RootSignature* rs_pu;
    ID3D12RootSignature* rs_p;
    ID3DBlob* dummy_vs;
    ID3DBlob* dummy_ps;
    u32 vendor, device;
    u64 driver_ver;
    wchar_t gpu_name[128];
    volatile LONG warm_idx, warm_dev_lost;
    volatile LONG64 warm_ok, warm_fail, warm_live;
    HANDLE warm_done;
    u64 warm_t0;
    int warm_stage;   /* 0 = VS, 1 = PS */
} s_fpb = { 0 };

static int ld_fpb_claim(u64 h)
{
    if (!s_fpb.claimed) return 1;
    if (!h) h = 1;
    int r = 1;
    AcquireSRWLockExclusive(&s_fpb.lock);
    for (u32 i = (u32)h & (s_fpb.claimed_cap - 1u), k = 0; k < s_fpb.claimed_cap; k++, i = (i + 1u) & (s_fpb.claimed_cap - 1u)) {
        if (s_fpb.claimed[i] == h) { r = 0; break; }
        if (!s_fpb.claimed[i]) { s_fpb.claimed[i] = h; break; }
    }
    ReleaseSRWLockExclusive(&s_fpb.lock);
    return r;
}

static void ld_fpb_add_vs_warm(u64 dh, u32 len, u32 input_mask)
{
    if (!s_fpb.only) return;
    AcquireSRWLockExclusive(&s_fpb.lock);
    if (s_fpb.vs_warm_n == s_fpb.vs_warm_cap) {
        const u32 nc = s_fpb.vs_warm_cap ? s_fpb.vs_warm_cap * 2u : 4096u;
        ld_fpb_vs_item* p = (ld_fpb_vs_item*)realloc(s_fpb.vs_warm, (size_t)nc * sizeof *p);
        if (p) { s_fpb.vs_warm = p; s_fpb.vs_warm_cap = nc; }
    }
    if (s_fpb.vs_warm_n < s_fpb.vs_warm_cap) {
        ld_fpb_vs_item* e = &s_fpb.vs_warm[s_fpb.vs_warm_n++];
        e->disk_hash = dh; e->text_len = len; e->input_mask = (u16)(input_mask & 0xFFFFu);
    }
    ReleaseSRWLockExclusive(&s_fpb.lock);
}

static void ld_fpb_add_ps_warm(u64 dh, u32 len, u8 nrt, u8 has_depth)
{
    if (!s_fpb.only) return;
    AcquireSRWLockExclusive(&s_fpb.lock);
    if (s_fpb.ps_warm_n == s_fpb.ps_warm_cap) {
        const u32 nc = s_fpb.ps_warm_cap ? s_fpb.ps_warm_cap * 2u : 32768u;
        ld_fpb_ps_item* p = (ld_fpb_ps_item*)realloc(s_fpb.ps_warm, (size_t)nc * sizeof *p);
        if (p) { s_fpb.ps_warm = p; s_fpb.ps_warm_cap = nc; }
    }
    if (s_fpb.ps_warm_n < s_fpb.ps_warm_cap) {
        ld_fpb_ps_item* e = &s_fpb.ps_warm[s_fpb.ps_warm_n++];
        e->disk_hash = dh; e->text_len = len; e->nrt = nrt; e->has_depth = has_depth;
    }
    ReleaseSRWLockExclusive(&s_fpb.lock);
}

static void ld_fpb_release(void);
static int ld_fpb_next(u8* kind, const char** t, u32* len, u32* ctrl)
{
    AcquireSRWLockExclusive(&s_fpb.lock);
    int got = 0;
    while (!got) {
        if (s_fpb.format >= 1) {
            if (s_fpb.pos + 9 > s_fpb.size) break;
            const u8 k = s_fpb.buf[s_fpb.pos];
            u32 n; memcpy(ctrl, s_fpb.buf + s_fpb.pos + 1, 4); memcpy(&n, s_fpb.buf + s_fpb.pos + 5, 4);
            if (s_fpb.pos + 9 + (size_t)n > s_fpb.size) { s_fpb.pos = s_fpb.size; break; }
            if ((k == 'F' || (s_fpb.format >= 2 && k == 'V')) && n) {
                *kind = k; *t = (const char*)s_fpb.buf + s_fpb.pos + 9; *len = n; got = 1;
            }
            s_fpb.pos += 9 + (size_t)n;
        } else {
            if (s_fpb.pos + 12 > s_fpb.size) break;
            u32 n; memcpy(&n, s_fpb.buf + s_fpb.pos + 8, 4);
            if (s_fpb.pos + 12 + (size_t)n > s_fpb.size) { s_fpb.pos = s_fpb.size; break; }
            if (n) { *kind = 'T'; *t = (const char*)s_fpb.buf + s_fpb.pos + 12; *len = n; *ctrl = 0; got = 1; }
            s_fpb.pos += 12 + (size_t)n;
        }
    }
    ReleaseSRWLockExclusive(&s_fpb.lock);
    return got;
}

static void ld_fpb_compile_one_vs(const char* text, u32 len, u32 input_mask, int strict)
{
    const u64 h = fnv1a(text, len, 1469598103934665603ull);
    const u64 dh = (strict ? h ^ 0x5354524943540000ull : h) ^ (s_ld_vk ? 0x5350525600000000ull : 0x4458494C00000000ull);
    const u64 ck = dh ^ 0x5600000000000000ull;
    if (!ld_fpb_claim(ck)) { InterlockedIncrement64(&s_fpb.skipped); InterlockedIncrement64(&s_fpb.vs_skipped); return; }
    char path[MAX_PATH];
    if (shader_disk_cache_path(path, 'V', dh, len) && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
        InterlockedIncrement64(&s_fpb.skipped);
        InterlockedIncrement64(&s_fpb.vs_skipped);
        ld_fpb_add_vs_warm(dh, len, input_mask);
        return;
    }
    char* alt = strict ? ld_vs_precise_text(text, len) : NULL;
    ID3DBlob *b = NULL, *err = NULL;
    const HRESULT hr = ld_dxc_compile(alt ? alt : text, alt ? strlen(alt) : len, 1, strict, &b, &err);
    free(alt);
    if (SUCCEEDED(hr) && b) {
        shader_disk_cache_store('V', text, len, dh, b);
        InterlockedIncrement64(&s_fpb.done);
        InterlockedIncrement64(&s_fpb.vs_done);
        ld_fpb_add_vs_warm(dh, len, input_mask);
    } else {
        InterlockedIncrement64(&s_fpb.vs_failed);
        if (InterlockedIncrement64(&s_fpb.failed) <= 8)
            fprintf(stderr, "[fpdyn-prebuild] VS %016llX (%u bytes, strict=%d) failed (hr 0x%08lX): %.300s\n",
                    (unsigned long long)h, len, strict, (unsigned long)hr,
                    err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "no diagnostic");
    }
    if (b) b->lpVtbl->Release(b);
    if (err) err->lpVtbl->Release(err);
}

static void ld_fpb_compile_one_ps(const char* text, u32 len)
{
    const u64 h = fnv1a(text, len, 1469598103934665603ull);
    const u64 dh = h ^ (s_ld_vk ? 0x5350525600000000ull : 0x4458494C00000000ull);
    const u64 ck = dh ^ 0x5000000000000000ull;
    if (!ld_fpb_claim(ck)) { InterlockedIncrement64(&s_fpb.skipped); InterlockedIncrement64(&s_fpb.ps_skipped); return; }
    u8 nrt = 1;
    if (strstr(text, "SV_TARGET3")) nrt = 4;
    else if (strstr(text, "SV_TARGET2")) nrt = 3;
    else if (strstr(text, "SV_TARGET1")) nrt = 2;
    else if (!strstr(text, "SV_TARGET0") && !strstr(text, "SV_TARGET")) nrt = 0;
    const u8 has_depth = strstr(text, "SV_Depth") != NULL ? 1 : 0;

    char path[MAX_PATH];
    if ((!s_ld_vk && ld_fpk_has(h, len)) || (shader_disk_cache_path(path, 'P', dh, len) && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)) {
        InterlockedIncrement64(&s_fpb.skipped);
        InterlockedIncrement64(&s_fpb.ps_skipped);
        ld_fpb_add_ps_warm(dh, len, nrt, has_depth);
        return;
    }
    char* alt = ld_fxc_regs_on() ? ld_fxc_regs_text(text, len) : NULL;
    ID3DBlob *b = NULL, *err = NULL;
    const HRESULT hr = ld_dxc_compile(alt ? alt : text, alt ? strlen(alt) : len, 0, 0, &b, &err);
    free(alt);
    if (SUCCEEDED(hr) && b) {
        shader_disk_cache_store('P', text, len, dh, b);
        InterlockedIncrement64(&s_fpb.done);
        InterlockedIncrement64(&s_fpb.ps_done);
        ld_fpb_add_ps_warm(dh, len, nrt, has_depth);
    } else {
        InterlockedIncrement64(&s_fpb.ps_failed);
        if (InterlockedIncrement64(&s_fpb.failed) <= 8)
            fprintf(stderr, "[fpdyn-prebuild] PS %016llX (%u bytes) failed (hr 0x%08lX): %.300s\n",
                    (unsigned long long)h, len, (unsigned long)hr,
                    err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "no diagnostic");
    }
    if (b) b->lpVtbl->Release(b);
    if (err) err->lpVtbl->Release(err);
}

static DWORD WINAPI ld_fpb_thread(void* arg)
{
    (void)arg;
    const char* ebg = getenv("LD_FP_PREBUILD_BG");
    const int bg = ebg && ebg[0] == '1';
    int prio = (s_fpb.only && !bg) ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_IDLE;
    SetThreadPriority(GetCurrentThread(), prio);
    t_ld_lowprio = 1;
    char* scratch = (char*)malloc(256u * 1024u);
    const int base_strict = ld_vs_strict();
    const char* es = getenv("LD_FP_PREBUILD_STRICT");
    const int also_strict = !base_strict && !(es && es[0] == '0');

    for (;;) {
        if (!s_fpb.only) {
            const int want = g_ps3_load_turbo ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_IDLE;
            if (want != prio) { prio = want; SetThreadPriority(GetCurrentThread(), prio); }
        }
        u8 kind = 0; const char* raw = NULL; u32 len = 0, ctrl = 0;
        if (!ld_fpb_next(&kind, &raw, &len, &ctrl)) break;
        if (!scratch) break;

        if (kind == 'V') {
            rsx_vp_set_branch_base(0);
            rsx_vp_input_analysis an;
            const int ok_an = rsx_vp_analyze_inputs((const u8*)raw, len, &an) > 0;
            const u32 cmask = (ok_an && an.exact) ? an.input_mask : 0xFFFFu;
            if (rsx_vp_decompile_compact_ex((const u8*)raw, len, 0u, cmask, scratch, 256u * 1024u) > 0) {
                const u32 vl = (u32)strlen(scratch);
                ld_fpb_compile_one_vs(scratch, vl, cmask, base_strict);
                if (also_strict) ld_fpb_compile_one_vs(scratch, vl, cmask, 1);
            } else {
                InterlockedIncrement64(&s_fpb.refused);
            }
            if (!ld_fp_prebuild_fast() && ok_an && an.exact && an.input_mask != 0xFFFFu) {
                if (rsx_vp_decompile_ex((const u8*)raw, len, 0u, scratch, 256u * 1024u) > 0) {
                    const u32 vl = (u32)strlen(scratch);
                    ld_fpb_compile_one_vs(scratch, vl, 0xFFFFu, base_strict);
                    if (also_strict) ld_fpb_compile_one_vs(scratch, vl, 0xFFFFu, 1);
                }
            }
        } else if (kind == 'F') {
            u32 nc = 0, m2d = 0;
            if (rsx_fp_decompile_dyn((const u8*)raw, len, ctrl, 0u, 0, scratch, 256u * 1024u, &nc, &m2d) > 0) {
                const u32 pl = (u32)strlen(scratch);
                const int is_mrt = strstr(scratch, "struct PSOutput") != NULL;
                ld_fpb_compile_one_ps(scratch, pl);
                /* Non-MRT shaders are only ~7% of disc FPs but account for 96.3% of all alpha-test draws. */
                if (!is_mrt) {
                    if (rsx_fp_decompile_dyn((const u8*)raw, len, ctrl, 0u, 1, scratch, 256u * 1024u, &nc, &m2d) > 0)
                        ld_fpb_compile_one_ps(scratch, (u32)strlen(scratch));
                }
            } else {
                InterlockedIncrement64(&s_fpb.refused);
            }
        } else {
            if (len < 256u * 1024u) {
                memcpy(scratch, raw, len); scratch[len] = 0;
                ld_fpb_compile_one_ps(scratch, len);
            }
        }
        const LONG64 c = InterlockedIncrement64(&s_fpb.prog_cnt);
        if ((c & 1023) == 0) {
            fprintf(stderr, "[fpdyn-prebuild] %lld of the list: compiled %lld (vs %lld ps %lld), there already %lld, failed %lld, not dyn %lld (%.0f s) %.1f%%\n",
                    (long long)c, (long long)s_fpb.done, (long long)s_fpb.vs_done, (long long)s_fpb.ps_done,
                    (long long)s_fpb.skipped, (long long)s_fpb.failed, (long long)s_fpb.refused,
                    (double)(ps3_qpc_us() - s_fpb.t0) / 1e6, 100.0 * (double)s_fpb.pos / (double)(s_fpb.size ? s_fpb.size : 1));
            if (s_fpb.only) fflush(stderr);
        }
    }
    free(scratch);
    ld_fpb_release();
    return 0;
}

static void ld_fpb_release(void)
{
    if (InterlockedDecrement64(&s_fpb.live) == 0) {
        fprintf(stderr, "[fpdyn-prebuild] DONE: compiled %lld (vs %lld ps %lld), there already %lld, failed %lld (vs %lld ps %lld), not dyn %lld in %.1f s\n",
                (long long)s_fpb.done, (long long)s_fpb.vs_done, (long long)s_fpb.ps_done,
                (long long)s_fpb.skipped, (long long)s_fpb.failed, (long long)s_fpb.vs_failed, (long long)s_fpb.ps_failed,
                (long long)s_fpb.refused, (double)(ps3_qpc_us() - s_fpb.t0) / 1e6);
        fflush(stderr);
        if (s_fpb.all_done) SetEvent(s_fpb.all_done);
        { const char* x = getenv("LD_FP_PREBUILD_EXIT"); if (x && x[0] == '1') TerminateProcess(GetCurrentProcess(), 0); }
    }
}

static const char* ld_fpb_list(char path[MAX_PATH])
{
    const char* f = getenv("LD_FP_PREBUILD");
    if (f && f[0] == '0' && !f[1]) return NULL;
    if (f && *f) return f;
    if (!shader_disk_cache_prepare()) return NULL;
    snprintf(path, MAX_PATH, "%s\\fpdyn_programs_v2.bin", g_ld_shader_disk_dir);
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return path;
    snprintf(path, MAX_PATH, "%s\\fpdyn_programs_v1.bin", g_ld_shader_disk_dir);
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES ? path : NULL;
}

static int ld_fpb_start(int only)
{
    char lp[MAX_PATH];
    const char* f = ld_fpb_list(lp);
    if (!f) return 0;
    if (!ld_dxc_on() || !shader_disk_cache_prepare()) { fprintf(stderr, "[fpdyn-prebuild] needs DXC and the disk cache: not run\n"); return 0; }
    InitializeSRWLock(&s_fpb.lock);
    s_fpb.buf = (u8*)ld_read_file(f, &s_fpb.size);
    if (!s_fpb.buf) { fprintf(stderr, "[fpdyn-prebuild] %s: cannot read\n", f); return 0; }
    s_fpb.format = 0; s_fpb.pos = 0;
    if (s_fpb.size >= 4 && !memcmp(s_fpb.buf, "FPL2", 4)) { s_fpb.format = 2; s_fpb.pos = 4; }
    else if (s_fpb.size >= 4 && !memcmp(s_fpb.buf, "FPL1", 4)) { s_fpb.format = 1; s_fpb.pos = 4; }
    { u64 lh = 1469598103934665603ull;
      for (size_t off = 0; off < s_fpb.size; ) {
          const u32 chunk = (u32)((s_fpb.size - off) > (16u << 20) ? (16u << 20) : (s_fpb.size - off));
          lh = fnv1a(s_fpb.buf + off, chunk, lh);
          off += chunk;
      }
      s_fpb.list_hash = lh; }
    const int acpus = ld_affinity_cpus();
    const char* e = getenv("LD_FP_PREBUILD_THREADS");
    int n = e ? atoi(e) : only ? acpus - 1 : acpus / 4;
    if (n < 1) n = 1; if (n > 32) n = 32;
    s_fpb.only = only; s_fpb.t0 = ps3_qpc_us(); s_fpb.live = n + 1;
    { size_t recs = 0, q = s_fpb.pos;
      while (s_fpb.format >= 1 ? q + 9 <= s_fpb.size : q + 12 <= s_fpb.size) {
          u32 ln; memcpy(&ln, s_fpb.buf + q + (s_fpb.format >= 1 ? 5 : 8), 4);
          q += (s_fpb.format >= 1 ? 9u : 12u) + (size_t)ln; recs++;
      }
      u32 cap = 1024u;
      while (cap < 4u * recs + 4096u && cap < (1u << 24)) cap <<= 1;
      s_fpb.claimed = (u64*)calloc(cap, sizeof(u64)); s_fpb.claimed_cap = s_fpb.claimed ? cap : 0u; }
    if (only) s_fpb.all_done = CreateEventA(NULL, TRUE, FALSE, NULL);
    fprintf(stderr, "[fpdyn-prebuild] %s (%.1f MB, %s): %d threads at %s priority\n", f, (double)s_fpb.size / 1048576.0,
            s_fpb.format == 2 ? "FPL2 VP+FP programs" : s_fpb.format == 1 ? "FPL1 FP programs" : "texts",
            n, only ? "below-normal" : "idle (below-normal on loading screens)");
    int started = 0;
    for (int i = 0; i < n; i++) {
        HANDLE th = CreateThread(NULL, 0, ld_fpb_thread, NULL, 0, NULL);
        if (th) { CloseHandle(th); started++; } else ld_fpb_release();
    }
    ld_fpb_release();
    return started;
}

/* ---- Phase 2: Headless D3D12 GPU driver shader warmup ---- */

static int ld_fpb_read_dxil(u32 stage, u64 dh, u32 text_len, u8** buf_io, u32* cap_io, u32* out_len)
{
    char path[MAX_PATH];
    if (!shader_disk_cache_path(path, stage, dh, text_len)) return 0;
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    shader_disk_cache_header h;
    int ok = fread(&h, sizeof h, 1, f) == 1 &&
             h.magic == SHADER_DISK_CACHE_MAGIC && h.version == SHADER_DISK_CACHE_VERSION &&
             h.stage == stage && h.source_hash == dh && h.source_length == text_len &&
             h.blob_length > 0 && h.blob_length <= SHADER_DISK_CACHE_MAX_BLOB;
    if (ok && h.blob_length > *cap_io) {
        u8* nb = (u8*)realloc(*buf_io, h.blob_length);
        if (!nb) ok = 0; else { *buf_io = nb; *cap_io = h.blob_length; }
    }
    if (ok) ok = fseek(f, (long)h.source_length, SEEK_CUR) == 0 &&
                 fread(*buf_io, 1, h.blob_length, f) == h.blob_length;
    fclose(f);
    if (ok) *out_len = h.blob_length;
    return ok;
}

static int ld_fpb_probe_gpu(u32* out_vendor, u32* out_device, u64* out_drv, wchar_t out_name[128], int make_dev)
{
    *out_vendor = 0; *out_device = 0; *out_drv = 0; out_name[0] = 0;
    IDXGIFactory4* fac = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&fac)) || !fac) return 0;
    IDXGIAdapter1* ad = NULL;
    IDXGIFactory6* f6 = NULL;
    int got = 0;
    const DXGI_GPU_PREFERENCE pref = getenv("LD_GPU_LOW_POWER") ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
                                                                : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
    if (SUCCEEDED(fac->lpVtbl->QueryInterface(fac, &IID_IDXGIFactory6, (void**)&f6)) && f6) {
        for (UINT i = 0; SUCCEEDED(f6->lpVtbl->EnumAdapterByGpuPreference(f6, i, pref,
                                                                          &IID_IDXGIAdapter1, (void**)&ad)); i++) {
            DXGI_ADAPTER_DESC1 d;
            if (SUCCEEDED(ad->lpVtbl->GetDesc1(ad, &d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                int ok = 1;
                if (make_dev) {
                    ok = SUCCEEDED(D3D12CreateDevice((IUnknown*)ad, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&s_fpb.dev)) && s_fpb.dev != NULL;
                }
                if (ok) {
                    LARGE_INTEGER umd; umd.QuadPart = 0;
                    ad->lpVtbl->CheckInterfaceSupport(ad, &IID_IDXGIDevice, &umd);
                    *out_vendor = d.VendorId; *out_device = d.DeviceId; *out_drv = (u64)umd.QuadPart;
                    wcsncpy(out_name, d.Description, 127); out_name[127] = 0;
                    got = 1;
                    ad->lpVtbl->Release(ad);
                    break;
                }
            }
            ad->lpVtbl->Release(ad); ad = NULL;
        }
        f6->lpVtbl->Release(f6);
    }
    if (!got) {
        if (make_dev) {
            if (SUCCEEDED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&s_fpb.dev)) && s_fpb.dev) {
                LUID luid = {0};
                s_fpb.dev->lpVtbl->GetAdapterLuid(s_fpb.dev, &luid);
                if (SUCCEEDED(fac->lpVtbl->EnumAdapterByLuid(fac, luid, &IID_IDXGIAdapter1, (void**)&ad)) && ad) {
                    DXGI_ADAPTER_DESC1 d; LARGE_INTEGER umd; umd.QuadPart = 0;
                    if (SUCCEEDED(ad->lpVtbl->GetDesc1(ad, &d))) {
                        ad->lpVtbl->CheckInterfaceSupport(ad, &IID_IDXGIDevice, &umd);
                        *out_vendor = d.VendorId; *out_device = d.DeviceId; *out_drv = (u64)umd.QuadPart;
                        wcsncpy(out_name, d.Description, 127); out_name[127] = 0;
                        got = 1;
                    }
                    ad->lpVtbl->Release(ad);
                }
            }
        } else if (SUCCEEDED(fac->lpVtbl->EnumAdapters1(fac, 0, &ad)) && ad) {
            DXGI_ADAPTER_DESC1 d; LARGE_INTEGER umd; umd.QuadPart = 0;
            if (SUCCEEDED(ad->lpVtbl->GetDesc1(ad, &d))) {
                ad->lpVtbl->CheckInterfaceSupport(ad, &IID_IDXGIDevice, &umd);
                *out_vendor = d.VendorId; *out_device = d.DeviceId; *out_drv = (u64)umd.QuadPart;
                wcsncpy(out_name, d.Description, 127); out_name[127] = 0;
                got = 1;
            }
            ad->lpVtbl->Release(ad);
        }
    }
    fac->lpVtbl->Release(fac);
    return got;
}

static int ld_fpb_open_d3d(void)
{
    if (!ld_fpb_probe_gpu(&s_fpb.vendor, &s_fpb.device, &s_fpb.driver_ver, s_fpb.gpu_name, 1) || !s_fpb.dev) return 0;
    g_ld_gpu_vendor = s_fpb.vendor; g_ld_gpu_device = s_fpb.device; g_ld_gpu_driver = s_fpb.driver_ver;

    /* Build headless rs_x and rs_u matching make_root_signature() */
    D3D12_DESCRIPTOR_RANGE xrange = {0}; xrange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; xrange.NumDescriptors = SRV_TABLE_SIZE;
    D3D12_DESCRIPTOR_RANGE srange = {0}; srange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; srange.NumDescriptors = SMP_TABLE_SIZE;
    D3D12_DESCRIPTOR_RANGE vrange = {0}; vrange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; vrange.NumDescriptors = RSX_DSP_NUM_VERTEX_TEXTURES; vrange.BaseShaderRegister = 16;
    D3D12_ROOT_PARAMETER xp[5]; memset(xp, 0, sizeof xp);
    xp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; xp[0].Descriptor.ShaderRegister = 0; xp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    xp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; xp[1].DescriptorTable.NumDescriptorRanges = 1; xp[1].DescriptorTable.pDescriptorRanges = &xrange; xp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    xp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; xp[2].DescriptorTable.NumDescriptorRanges = 1; xp[2].DescriptorTable.pDescriptorRanges = &srange; xp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    xp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; xp[3].DescriptorTable.NumDescriptorRanges = 1; xp[3].DescriptorTable.pDescriptorRanges = &vrange; xp[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    xp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; xp[4].Descriptor.ShaderRegister = 1; xp[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC vsmp[RSX_DSP_NUM_VERTEX_TEXTURES]; memset(vsmp, 0, sizeof vsmp);
    for (u32 i = 0; i < RSX_DSP_NUM_VERTEX_TEXTURES; i++) {
        vsmp[i].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        vsmp[i].AddressU = vsmp[i].AddressV = vsmp[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        vsmp[i].MaxLOD = D3D12_FLOAT32_MAX; vsmp[i].ShaderRegister = i; vsmp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    }
    D3D12_ROOT_SIGNATURE_DESC rsd = {0};
    rsd.NumParameters = 5; rsd.pParameters = xp; rsd.NumStaticSamplers = RSX_DSP_NUM_VERTEX_TEXTURES; rsd.pStaticSamplers = vsmp;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob *sig = NULL, *err = NULL;
    if (SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) && sig) {
        s_fpb.dev->lpVtbl->CreateRootSignature(s_fpb.dev, 0, sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                                               &IID_ID3D12RootSignature, (void**)&s_fpb.rs_x);
        sig->lpVtbl->Release(sig);
    }
    if (err) { err->lpVtbl->Release(err); err = NULL; }

    D3D12_DESCRIPTOR_RANGE ur[3]; memset(ur, 0, sizeof ur);
    for (u32 i = 0; i < 3; i++) {
        ur[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ur[i].NumDescriptors = i ? 16u : SRV_TABLE_SIZE;
        ur[i].RegisterSpace = i;
        ur[i].OffsetInDescriptorsFromTableStart = 0;
    }
    D3D12_ROOT_PARAMETER up[7]; memcpy(up, xp, sizeof xp);
    up[1].DescriptorTable.NumDescriptorRanges = 3; up[1].DescriptorTable.pDescriptorRanges = ur;
    memset(&up[5], 0, sizeof up[5]); up[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; up[5].Descriptor.ShaderRegister = 2; up[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    memset(&up[6], 0, sizeof up[6]); up[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; up[6].Descriptor.ShaderRegister = 3; up[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_ROOT_SIGNATURE_DESC ud = rsd; ud.NumParameters = 7; ud.pParameters = up;
    sig = NULL;
    if (SUCCEEDED(D3D12SerializeRootSignature(&ud, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) && sig) {
        s_fpb.dev->lpVtbl->CreateRootSignature(s_fpb.dev, 0, sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                                               &IID_ID3D12RootSignature, (void**)&s_fpb.rs_u);
        sig->lpVtbl->Release(sig);
    }
    if (err) { err->lpVtbl->Release(err); err = NULL; }

    /* Build headless rs_pu matching gp_make_rootsig()'s g.rootsig_pu (GP_PULL=1 + FPDYN v2) */
    D3D12_ROOT_PARAMETER xpu[9]; memcpy(xpu, xp, sizeof xp);
    xpu[1].DescriptorTable.NumDescriptorRanges = 3; xpu[1].DescriptorTable.pDescriptorRanges = ur;
    memset(&xpu[5], 0, sizeof xpu[5]); xpu[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; xpu[5].Descriptor.ShaderRegister = 20; xpu[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    memset(&xpu[6], 0, sizeof xpu[6]); xpu[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; xpu[6].Descriptor.ShaderRegister = 21; xpu[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    memset(&xpu[7], 0, sizeof xpu[7]); xpu[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; xpu[7].Constants.ShaderRegister = 4; xpu[7].Constants.Num32BitValues = 36; xpu[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    memset(&xpu[8], 0, sizeof xpu[8]); xpu[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; xpu[8].Descriptor.ShaderRegister = 2; xpu[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC pud = rsd; pud.NumParameters = 9; pud.pParameters = xpu;
    sig = NULL;
    if (SUCCEEDED(D3D12SerializeRootSignature(&pud, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) && sig) {
        s_fpb.dev->lpVtbl->CreateRootSignature(s_fpb.dev, 0, sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                                               &IID_ID3D12RootSignature, (void**)&s_fpb.rs_pu);
        sig->lpVtbl->Release(sig);
    }
    if (err) { err->lpVtbl->Release(err); err = NULL; }

    /* Build headless rs_p matching gp_make_rootsig()'s g.rootsig_p (GP_PULL=1 non-dyn recipes) */
    D3D12_ROOT_PARAMETER xpp[8]; memcpy(xpp, xp, sizeof xp);
    memset(&xpp[5], 0, sizeof xpp[5]); xpp[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; xpp[5].Descriptor.ShaderRegister = 20; xpp[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    memset(&xpp[6], 0, sizeof xpp[6]); xpp[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; xpp[6].Descriptor.ShaderRegister = 21; xpp[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    memset(&xpp[7], 0, sizeof xpp[7]); xpp[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; xpp[7].Constants.ShaderRegister = 4; xpp[7].Constants.Num32BitValues = 36; xpp[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_ROOT_SIGNATURE_DESC ppd = rsd; ppd.NumParameters = 8; ppd.pParameters = xpp;
    sig = NULL;
    if (SUCCEEDED(D3D12SerializeRootSignature(&ppd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) && sig) {
        s_fpb.dev->lpVtbl->CreateRootSignature(s_fpb.dev, 0, sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                                               &IID_ID3D12RootSignature, (void**)&s_fpb.rs_p);
        sig->lpVtbl->Release(sig);
    }
    if (err) { err->lpVtbl->Release(err); err = NULL; }

    /* Compile minimal dummy VS & PS for per-stage driver warming */
    static const char k_dvs[] =
        "struct PSInput { float4 position:SV_POSITION; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
        "  float4 tc0:TEXCOORD0; float4 tc1:TEXCOORD1; float4 tc2:TEXCOORD2; float4 tc3:TEXCOORD3;\n"
        "  float4 tc4:TEXCOORD4; float4 tc5:TEXCOORD5; float4 tc6:TEXCOORD6; float4 tc7:TEXCOORD7;\n"
        "  float4 tc8:TEXCOORD8; float4 tc9:TEXCOORD9; };\n"
        "PSInput main(uint id : SV_VertexID) { PSInput o = (PSInput)0; o.position = float4(0,0,0,1); return o; }\n";
    static const char k_dps[] = "float4 main() : SV_TARGET0 { return float4(0,0,0,1); }\n";
    if (!ld_dxc_on()) return 0;
    ld_dxc_compile(k_dvs, sizeof(k_dvs) - 1, 1, 0, &s_fpb.dummy_vs, &err);
    if (err) { err->lpVtbl->Release(err); err = NULL; }
    ld_dxc_compile(k_dps, sizeof(k_dps) - 1, 0, 0, &s_fpb.dummy_ps, &err);
    if (err) { err->lpVtbl->Release(err); err = NULL; }
    return s_fpb.rs_x && s_fpb.rs_u && s_fpb.rs_pu && s_fpb.dummy_vs && s_fpb.dummy_ps;
}

static DWORD WINAPI ld_fpb_warm_thread(void* arg)
{
    (void)arg;
    const char* ebg = getenv("LD_FP_PREBUILD_BG");
    SetThreadPriority(GetCurrentThread(), (ebg && ebg[0] == '1') ? THREAD_PRIORITY_IDLE : THREAD_PRIORITY_BELOW_NORMAL);
    u8* buf = NULL; u32 cap = 0, blen = 0;
    const u32 total = s_fpb.vs_warm_n + s_fpb.ps_warm_n;
    D3D12_INPUT_ELEMENT_DESC il[16];
    for (;;) {
        if (InterlockedCompareExchange(&s_fpb.warm_dev_lost, 0, 0) != 0) break;
        const LONG idx = InterlockedIncrement(&s_fpb.warm_idx) - 1;
        if ((u32)idx >= total) break;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
        memset(&d, 0, sizeof d);
        d.SampleMask = UINT_MAX;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.SampleDesc.Count = 1;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;

        int ok_read = 0;
        if ((u32)idx < s_fpb.vs_warm_n) {
            const ld_fpb_vs_item* it = &s_fpb.vs_warm[idx];
            ok_read = ld_fpb_read_dxil('V', it->disk_hash, it->text_len, &buf, &cap, &blen);
            if (ok_read) {
                u32 ne = 0;
                for (u32 a = 0; a < 16; a++) {
                    if (!(it->input_mask & (1u << a))) continue;
                    memset(&il[ne], 0, sizeof il[ne]);
                    il[ne].SemanticName = "ATTR";
                    il[ne].SemanticIndex = a;
                    il[ne].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                    il[ne].AlignedByteOffset = ne * 16u;
                    il[ne].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
                    ne++;
                }
                d.pRootSignature = s_fpb.rs_x;
                d.InputLayout.pInputElementDescs = ne ? il : NULL;
                d.InputLayout.NumElements = ne;
                d.VS.pShaderBytecode = buf; d.VS.BytecodeLength = blen;
                d.PS.pShaderBytecode = s_fpb.dummy_ps->lpVtbl->GetBufferPointer(s_fpb.dummy_ps);
                d.PS.BytecodeLength = s_fpb.dummy_ps->lpVtbl->GetBufferSize(s_fpb.dummy_ps);
                d.NumRenderTargets = 1;
                d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            }
        } else {
            const ld_fpb_ps_item* it = &s_fpb.ps_warm[(u32)idx - s_fpb.vs_warm_n];
            ok_read = ld_fpb_read_dxil('P', it->disk_hash, it->text_len, &buf, &cap, &blen);
            if (ok_read) {
                d.pRootSignature = s_fpb.rs_u;
                d.VS.pShaderBytecode = s_fpb.dummy_vs->lpVtbl->GetBufferPointer(s_fpb.dummy_vs);
                d.VS.BytecodeLength = s_fpb.dummy_vs->lpVtbl->GetBufferSize(s_fpb.dummy_vs);
                d.PS.pShaderBytecode = buf; d.PS.BytecodeLength = blen;
                d.NumRenderTargets = it->nrt;
                for (u32 r = 0; r < it->nrt && r < 4; r++) {
                    d.RTVFormats[r] = DXGI_FORMAT_R8G8B8A8_UNORM;
                    d.BlendState.RenderTarget[r].RenderTargetWriteMask = 0xF;
                }
                if (it->has_depth || it->nrt == 0) {
                    d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
                    d.DepthStencilState.DepthEnable = TRUE;
                    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
                    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
                }
            }
        }
        if (ok_read) {
            /* Driver shader cache keys on (shader_bytecode, root_signature):
             * FPDYN v2 uses one unified root signature (rs_pu) for BOTH GP_PULL=1 and GP_PULL=0/non-pulled draws,
             * halving driver warmup time and keeping NVIDIA DXCache (~1.05 GB) well below its 2 GiB per-exe cap. */
            d.pRootSignature = s_fpb.rs_pu;
            ID3D12PipelineState* pso = NULL;
            const HRESULT hr = s_fpb.dev->lpVtbl->CreateGraphicsPipelineState(s_fpb.dev, &d, &IID_ID3D12PipelineState, (void**)&pso);
            if (SUCCEEDED(hr) && pso) { pso->lpVtbl->Release(pso); InterlockedIncrement64(&s_fpb.warm_ok); }
            else {
                const HRESULT dr = s_fpb.dev ? s_fpb.dev->lpVtbl->GetDeviceRemovedReason(s_fpb.dev) : S_OK;
                if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                    hr == DXGI_ERROR_DEVICE_HUNG || dr != S_OK) {
                    if (InterlockedExchange(&s_fpb.warm_dev_lost, 1) == 0)
                        fprintf(stderr, "[fpdyn-prebuild] GPU device removed/reset during warmup (hr=0x%08lX reason=0x%08lX)\n",
                                (unsigned long)hr, (unsigned long)dr);
                    break;
                }
                if (InterlockedIncrement64(&s_fpb.warm_fail) <= 8)
                    fprintf(stderr, "[fpdyn-prebuild] warm PSO #%ld (%s) failed hr=0x%08lX\n",
                            (long)idx, (u32)idx < s_fpb.vs_warm_n ? "VS" : "PS", (unsigned long)hr);
            }
        } else {
            InterlockedIncrement64(&s_fpb.warm_fail);
        }
        const LONG64 done = s_fpb.warm_ok + s_fpb.warm_fail;
        if ((done & 511) == 0) {
            fprintf(stderr, "[fpdyn-prebuild] warm: %lld/%u (ok %lld, fail %lld) %.1f%% (%.0f s)\n",
                    (long long)done, total, (long long)s_fpb.warm_ok, (long long)s_fpb.warm_fail,
                    100.0 * (double)done / (double)(total ? total : 1),
                    (double)(ps3_qpc_us() - s_fpb.warm_t0) / 1e6);
            fflush(stderr);
        }
    }
    free(buf);
    if (InterlockedDecrement64(&s_fpb.warm_live) == 0 && s_fpb.warm_done) SetEvent(s_fpb.warm_done);
    return 0;
}

static void ld_fpb_close_d3d(void)
{
    if (s_fpb.dummy_vs) { s_fpb.dummy_vs->lpVtbl->Release(s_fpb.dummy_vs); s_fpb.dummy_vs = NULL; }
    if (s_fpb.dummy_ps) { s_fpb.dummy_ps->lpVtbl->Release(s_fpb.dummy_ps); s_fpb.dummy_ps = NULL; }
    if (s_fpb.rs_p) { s_fpb.rs_p->lpVtbl->Release(s_fpb.rs_p); s_fpb.rs_p = NULL; }
    if (s_fpb.rs_pu) { s_fpb.rs_pu->lpVtbl->Release(s_fpb.rs_pu); s_fpb.rs_pu = NULL; }
    if (s_fpb.rs_u) { s_fpb.rs_u->lpVtbl->Release(s_fpb.rs_u); s_fpb.rs_u = NULL; }
    if (s_fpb.rs_x) { s_fpb.rs_x->lpVtbl->Release(s_fpb.rs_x); s_fpb.rs_x = NULL; }
    if (s_fpb.dev) { s_fpb.dev->lpVtbl->Release(s_fpb.dev); s_fpb.dev = NULL; }
}

static int ld_fpb_run_warm(void)
{
    const char* ew = getenv("LD_FP_PREBUILD_WARM");
    if (ew && ew[0] == '0') return 0;
    const u32 total = s_fpb.vs_warm_n + s_fpb.ps_warm_n;
    if (!total || !s_fpb.dev) return 0;

    const char* ef = getenv("LD_FP_PREBUILD_FORCE_WARM");
    ld_fpw_stamp_t prev;
    if (!(ef && ef[0] == '1') && ld_fpw_read(&prev) &&
        prev.vendor == s_fpb.vendor && prev.device == s_fpb.device &&
        prev.driver_ver == s_fpb.driver_ver && prev.list_hash == s_fpb.list_hash &&
        prev.n_vs == s_fpb.vs_warm_n && prev.n_ps == s_fpb.ps_warm_n) {
        fprintf(stderr, "[fpdyn-prebuild] WARM DONE: already warmed for %ls (%u VS, %u PS, 0.0 s)\n",
                s_fpb.gpu_name, s_fpb.vs_warm_n, s_fpb.ps_warm_n);
        fflush(stderr);
        return 0;
    }
    const int acpus = ld_affinity_cpus();
    const char* et = getenv("LD_FP_WARM_THREADS");
    const char* ebg = getenv("LD_FP_PREBUILD_BG");
    int nt = et && atoi(et) > 0 ? atoi(et)
           : (ebg && ebg[0] == '1') ? 1
           : acpus - 1;
    if (nt < 1) nt = 1;
    /* Cap AMD default at 8 threads (linear scaling verified on Adrenalin, with automatic fallback to 2 on device-removed). */
    const int max_nt = (s_fpb.vendor == 0x1002 && !(et && atoi(et) > 0)) ? 8 : 16;
    if (nt > max_nt) nt = max_nt;

    for (int attempt = 0; attempt < 2; attempt++) {
        s_fpb.warm_idx = 0; s_fpb.warm_dev_lost = 0; s_fpb.warm_ok = 0; s_fpb.warm_fail = 0;
        s_fpb.warm_live = nt + 1;
        s_fpb.warm_t0 = ps3_qpc_us();
        if (s_fpb.warm_done) CloseHandle(s_fpb.warm_done);
        s_fpb.warm_done = CreateEventA(NULL, TRUE, FALSE, NULL);
        fprintf(stderr, "[fpdyn-prebuild] warming GPU driver (%ls, %u VS + %u PS = %u shaders) on %d threads...\n",
                s_fpb.gpu_name, s_fpb.vs_warm_n, s_fpb.ps_warm_n, total, nt);
        fflush(stderr);
        for (int i = 0; i < nt; i++) {
            HANDLE th = CreateThread(NULL, 0, ld_fpb_warm_thread, NULL, 0, NULL);
            if (th) CloseHandle(th);
            else if (InterlockedDecrement64(&s_fpb.warm_live) == 0 && s_fpb.warm_done) SetEvent(s_fpb.warm_done);
        }
        if (InterlockedDecrement64(&s_fpb.warm_live) == 0 && s_fpb.warm_done) SetEvent(s_fpb.warm_done);
        WaitForSingleObject(s_fpb.warm_done, INFINITE);
        if (s_fpb.warm_dev_lost && nt > 2 && attempt == 0) {
            fprintf(stderr, "[fpdyn-prebuild] device lost on %d threads: reopening D3D12 and falling back to 2 threads\n", nt);
            fflush(stderr);
            ld_fpb_close_d3d();
            if (!ld_fpb_open_d3d()) break;
            nt = 2;
            continue;
        }
        break;
    }
    const double secs = (double)(ps3_qpc_us() - s_fpb.warm_t0) / 1e6;
    fprintf(stderr, "[fpdyn-prebuild] WARM DONE: vs %u, ps %u, ok %lld, fail %lld in %.1f s (%ls)\n",
            s_fpb.vs_warm_n, s_fpb.ps_warm_n, (long long)s_fpb.warm_ok, (long long)s_fpb.warm_fail, secs, s_fpb.gpu_name);
    fflush(stderr);
    if (!s_fpb.warm_dev_lost && s_fpb.warm_ok > 0 && (u64)s_fpb.warm_fail * 100ull <= (u64)total) {
        ld_fpw_stamp_t st;
        memset(&st, 0, sizeof st);
        st.magic = LD_FPW_MAGIC; st.form = 2u;
        st.vendor = s_fpb.vendor; st.device = s_fpb.device; st.driver_ver = s_fpb.driver_ver;
        st.list_hash = s_fpb.list_hash; st.n_vs = s_fpb.vs_warm_n; st.n_ps = s_fpb.ps_warm_n;
        ld_fpw_write(&st);
    }
    return (s_fpb.warm_dev_lost || s_fpb.warm_ok == 0 || (u64)s_fpb.warm_fail * 100ull > (u64)total) ? 1 : 0;
}

/* LD_FP_WARM_CHECK=1: fast (<30 ms) check whether fpdyn_warmed_v2.bin matches live GPU+driver (0=OK, 10=STALE, 11=MISSING).
 * LD_FP_PREBUILD_ONLY=1: compile all shaders + warm GPU driver before game start (no window, no save, no guest). */
int rsx_fp_prebuild_main(void)
{
    const char* ec = getenv("LD_FP_WARM_CHECK");
    if (ec && ec[0] == '1') {
        u32 v = 0, d = 0; u64 drv = 0; wchar_t gname[128];
        if (!ld_fpb_probe_gpu(&v, &d, &drv, gname, 0)) {
            fprintf(stderr, "[fpdyn-check] MISSING reason=no_gpu\n"); fflush(stderr);
            return 11;
        }
        ld_fpw_stamp_t st;
        if (!ld_fpw_read(&st) || st.n_ps == 0) {
            fprintf(stderr, "[fpdyn-check] MISSING vendor=0x%04X device=0x%04X driver=0x%016llX gpu=%ls\n",
                    v, d, (unsigned long long)drv, gname); fflush(stderr);
            return 11;
        }
        if (st.vendor != v || st.device != d) {
            fprintf(stderr, "[fpdyn-check] STALE reason=gpu_changed vs=%u ps=%u vendor=0x%04X device=0x%04X driver=0x%016llX gpu=%ls\n",
                    st.n_vs, st.n_ps, v, d, (unsigned long long)drv, gname); fflush(stderr);
            return 10;
        }
        if (st.driver_ver != drv) {
            fprintf(stderr, "[fpdyn-check] STALE reason=driver_changed vs=%u ps=%u vendor=0x%04X device=0x%04X driver=0x%016llX gpu=%ls\n",
                    st.n_vs, st.n_ps, v, d, (unsigned long long)drv, gname); fflush(stderr);
            return 10;
        }
        fprintf(stderr, "[fpdyn-check] OK vs=%u ps=%u vendor=0x%04X device=0x%04X driver=0x%016llX gpu=%ls\n",
                st.n_vs, st.n_ps, v, d, (unsigned long long)drv, gname); fflush(stderr);
        return 0;
    }
    const char* e = getenv("LD_FP_PREBUILD_ONLY");
    if (!(e && e[0] == '1')) return -1;
    { const char* ebg = getenv("LD_FP_PREBUILD_BG"); if (ebg && ebg[0] == '1') SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS); }
    fprintf(stderr, "[fpdyn-prebuild] LD_FP_PREBUILD_ONLY: compiling shaders and warming GPU driver (game does not start)\n");
    fflush(stderr);
    if (!ld_fpb_open_d3d())
        fprintf(stderr, "[fpdyn-prebuild] warning: headless D3D12 device unavailable (DXC only, no driver warmup)\n");
    if (!ld_fpb_start(1)) { fprintf(stderr, "[fpdyn-prebuild] nothing to build (no list, or no DXC)\n"); return 3; }
    WaitForSingleObject(s_fpb.all_done, INFINITE);
    /* Allow <=2% obscure non-zero-branch_base disc VPs to skip DXC, while requiring 0 PS failures. */
    const int phase1_ok = s_fpb.ps_failed == 0 && (s_fpb.vs_warm_n + s_fpb.ps_warm_n) > 0 &&
                          (u64)s_fpb.vs_failed * 50ull <= (u64)(s_fpb.vs_warm_n + 1u);
    int rc = phase1_ok ? 0 : 1;
    if (!rc && s_fpb.dev) {
        if (ld_fpb_run_warm() != 0) rc = 2;
        else { const char* ep = getenv("LD_FP_PREBUILD_PSOLIB"); if (ep && ep[0] == '1') ld_fpb_run_psolib(); }
    }
    ld_fpb_close_d3d();
    return rc;
}
