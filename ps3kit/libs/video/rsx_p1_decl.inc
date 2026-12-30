/*
 * rsx_p1_decl.inc -- fps240 P1 step 2 (P1=1, P1_K=1; 2026-12-05): the part of
 * rsx_p1.inc that rsx_live_draw.c needs before it. Included right after
 * `static ld_state g;`. What P1 is: ascension host/fps240/p1/DESIGN.md
 * ("Step 2"); the code and its switches: rsx_p1.inc (included at the end of
 * rsx_live_draw.c). Unset P1 (the default): g_ld_p1_on stays 0, every role is
 * SERIAL, LD_RSX is &g.rsx and nothing below changes a thing.
 */

/* A thread's part while P1 runs: the FIFO walker (A) keeps a raw register copy, logs the words and captures each
 * draw's guest reads; the recorder (R) replays the log through the usual dispatch and sinks. SERIAL: P1 off. */
enum { P1_ROLE_SERIAL = 0, P1_ROLE_A = 1, P1_ROLE_R = 2,
       P1_ROLE_W = 3 };   /* ACUT S3 (ACUT_W=K): a capture worker (rsx_p1.inc "ACUT S3") */
static __declspec(thread) int t_p1_role;
/* R: guest_ptr reads guest memory itself (a LIVE draw's fetch, the verify mode's second fetch, a write-back),
 * not the capture. */
static __declspec(thread) int t_p1_live;
/* The register file the vertex fetch reads (ld_collect_index_range, fetch_batches_hoisted): A's raw copy on A,
 * else g.rsx. */
static __declspec(thread) const rsx_dispatch* t_ld_rsx;
#define LD_RSX ((const rsx_dispatch*)(t_ld_rsx ? t_ld_rsx : &g.rsx))

volatile int g_ld_p1_on;          /* P1 runs (A logs and captures, R draws); cellGcmSys.c reads it */
static int g_p1_enabled = -1;     /* P1 resolved at init: 1 usable, else 0 */
static int g_p1_in_sink_flip;     /* inside sink_flip's present: P1 never starts there */
static int p1_requested(void);    /* P1=1 asked for (OCCL / LD_EQ_CHECK are forced off with it) */
static long long s_p1_sgn_skip;   /* LD_SURF_GUEST_NEWER checks the recorder answered 0 (the write watch is A's) */

static void p1_init(void);
static void p1_a_word(u32 method, u32 arg);
static void p1_a_sync_point(void);
static void p1_a_flush(void);
static int  p1_a_blit(const u32* a);
static void p1_a_push_args(u32 op, const u32* args, u32 n);
static void p1_a_stop(void);
static void p1_stats_window(void);
static int  p1_pump_messages(void);
static const u8* p1_r_guest_ptr(u32 location, u32 offset, u32 min_bytes, void* ra);
static const u8* p1_probe_ptr(u32 location, u32 offset, u32 min_bytes);
static int  p1_r_tex_hash(const rsx_dsp_texture* t, u64* hash, int* readable);
static u64  p1_r_tex_live_hash(const rsx_dsp_texture* t, int* readable);
static void p1_r_tex_late_begin(const rsx_dsp_texture* t, u64 hash);
static void p1_r_tex_late_end(void);
static int  p1_r_tex_late_live(void);
static void p1_r_fetch(const rsx_vertex_layout_plan* used);
static int  p1_r_gp_fallback(u32 stride, u64* vb_bytes);
static void ld_present_body(u32 buffer_id);
/* p1fix (2026-12-05): A keeps a draw's raw spans instead of converting it (fetch_batches_hoisted); the end of a walker
 * pass publishes (cellGcmSys.c). */
static int  p1_a_raw_ok(const rsx_vertex_fetch_plan* plan, const rsx_vertex_layout_plan* layout);
void rsx_live_draw_p1_kick(void);
/* Record kinds in the ring (rsx_p1.inc). p1k2: P1_OP_SNAP = A's register snapshot at a chunk's start. */
enum { P1_OP_PAD = 1, P1_OP_MB, P1_OP_DRAW, P1_OP_PRESENT, P1_OP_FLIPW, P1_OP_BLIT, P1_OP_RESOLVE,
       P1_OP_NOTE_RESOLVE, P1_OP_FLUSH, P1_OP_SNAP,
       P1_OP_TWIN,       /* EDGE_TWIN: the next ZPASS report's number */
       P1_OP_DRAWREF };   /* ACUT S3: A's part of draw n; its record is in worker (n's block % K)'s ring */

/* fps240 P1 step 3 (p1k2, 2026-12-05; ascension host/fps240/p1/DESIGN.md section 6 "Step 3"; switches in rsx_p1.inc).
 * 3a P1_TLS=1: the "TL" globals below are reached through a thread-local pointer per variable. Every thread points
 * at the main copy (name##_main: today's variable, today's behaviour); with P1_TLS=1 each recorder thread points at
 * its own copy, and the values follow the translation by copy where it moves between threads (P1 start / stop, the
 * K=2 chunk hand-off). P1_TL_DEF(T, name) after `static T name##_main ...;`, then `#define name (*t_tl_##name)`. */
#define P1_KMAX 2
#define P1_TL_DEF(T, name)                                                                                     \
    static T name##_tl[P1_KMAX];                                                                           \
    static __declspec(thread) T* t_tl_##name = &name##_main;                                               \
    static void p1_tl_bind_##name(int k) { t_tl_##name = k < 0 ? &name##_main : &name##_tl[k]; }          \
    static void* p1_tl_inst_##name(int k) { return k < 0 ? (void*)&name##_main : (void*)&name##_tl[k]; }
/* 3c P1_CL=1: the recorder's per-chunk submits (an early submit per chunk, rsx_p1.inc), their allocators per present
 * pair: reset where ld_flush resets OCCL's (the pair's fence passed / a full flush). */
static void p1_cl_pair_reset(int pair);
static void p1_cl_sync_reset(void);
/* 3b P1_DIR=1: a draw's colour-target key as A decided it (current_surface on the recorder). */
static int  p1_r_dir_key(const rsx_dsp_surface* sf, u32* key);
/* gpdirect (2026-12-05, P1_GPDIRECT=1; rsx_p1.inc "gpdirect"): A writes each pulled draw's upload image straight into
 * a persistently mapped UPLOAD-heap ring (s_p1_gpd); the recorder binds it there (dc.p1_gpd_va), no copy. Every
 * Signal(v) on the queue after recorded draws calls p1_gpd_signaled(v): "the regions of every draw the recorder has
 * finished so far are free once v is reached". Unset: g_p1_gpd_on stays 0 and nothing else runs. */
static volatile int g_p1_gpd_on;
static void p1_gpd_signaled(u64 v);
/* ACUT S1 C1 (2026-12-05, P1_IBDIRECT=1; ascension host/fps240/p1/ACUT.md section 4, rsx_p1.inc "ACUT"): on A, the W2
 * index pass (w2_idx_collect) writes the draw's 16-bit indices straight into gpdirect's GPU-visible ring
 * (p1_a_ibd_take: room, or NULL = today's staging copy); p1_a_ibd_keep: the pass succeeded, the draw may use them
 * (P1_IBD_VERIFY / P1_VERIFY: returns 1 = also make today's staging copy for the record). The recorder binds that VA
 * (dc.p1_ibd_va) instead of gg2_icopy into its own index ring. Unset: g_p1_ibd_on stays 0, nothing else runs. */
static volatile int g_p1_ibd_on;
static u16* p1_a_ibd_take(u32 n);
static int  p1_a_ibd_keep(void);
static void p1_r_ibd_note(int bound);
/* ACUT S3 (2026-12-05, ACUT_W=<K>; ascension host/fps240/p1/ACUT-S3.md, rsx_p1.inc "ACUT S3"): the fetch path's
 * per-draw memos and scratch, per thread. Every name below was a file static of rsx_live_draw.c (or a field of
 * rsx_p1.inc's s_p1_acut); it is now reached through t_fx. Every thread points at s_fx_main (today's variables, today's
 * behaviour) unless ACUT_W runs: then A uses s_fx_a and each capture worker its own (a memo is a pure cache, so a copy
 * per thread is exact; the scratch is per draw). gsub: the GPD / IBD sub-ring the thread allocates in; in / gn / cn:
 * where p1_a_ibd_take / p1_gpd_alloc / p1_a_gp_image_ring count (set by p1_init; s_fx_main: s_p1_in / s_p1_gn /
 * s_p1_cn). Unset ACUT_W: only s_fx_main is used. */
typedef struct {
    struct { int valid; u32 r[81]; rsx_vertex_fetch_attr a[RSX_DSP_NUM_VERTEX_ATTR]; u32 div; } wf_fp;   /* s_wf_fp */
    unsigned wf_fp_gen, f240_fpl_gen;                       /* s_wf_fp_gen (starts at 1), s_f240_fpl_gen */
    const rsx_vertex_fetch_plan* f240_fpl_plan;             /* s_f240_fpl_plan */
    u16* w2_ib16; u32 w2_ib16_cap;                          /* s_w2_ib16, s_w2_ib16_cap */
    u16* ibd_cur; u32 ibd_off, ibd_n; u64 ibd_end; int ibd_ok;   /* s_p1_acut.cur / cur_off / cur_n / cur_end / cur_ok */
    int gsub;                                               /* ACUT S3: its GPD / IBD sub-ring */
    volatile long long *in, *gn, *cn;                       /* its counters (see above) */
} p1_fx;
static p1_fx s_fx_main = { .wf_fp_gen = 1 };
static __declspec(thread) p1_fx* t_fx = &s_fx_main;
#define s_wf_fp         (t_fx->wf_fp)
#define s_wf_fp_gen     (t_fx->wf_fp_gen)
#define s_f240_fpl_gen  (t_fx->f240_fpl_gen)
#define s_f240_fpl_plan (t_fx->f240_fpl_plan)
#define s_w2_ib16       (t_fx->w2_ib16)
#define s_w2_ib16_cap   (t_fx->w2_ib16_cap)
static int p1_role_aw(void) { return t_p1_role == P1_ROLE_A || t_p1_role == P1_ROLE_W; }   /* A or a capture worker */
