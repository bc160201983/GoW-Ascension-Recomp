/*
 * rsx_acut.inc -- fps240 ACUT S3 (2026-12-05; ascension host/fps240/p1/ACUT-S3.md, ACUT.md section 7 S3): ACUT_W=<K>
 * capture workers. Included right after rsx_p1.inc (it uses its statics and the types of its "ACUT S3" block).
 * Default off: ACUT_W unset, s_acw.on stays 0, g_acut_w_on stays 0 and nothing here runs (rsx_p1.inc tests one flag).
 *
 *  A (the walker) at each END: the END's register effects, the drawable predicate (p1_acut_pred: registers and batch
 *    lists only), its own part -- the fragment program and the texture / vertex-texture checks on its trackers, which
 *    stay A's -- and a DRAWREF record (P1_OP_DRAWREF) in the P1 ring. Draws it cannot hand over (not captured, movie
 *    mode, END without BEGIN, an uncertain predicate, after a failed check) it captures itself as today (P1_OP_DRAW in
 *    the P1 ring, its GPD / IBD sub-ring K).
 *  Worker k (P1_ROLE_W) replays the P1 ring's word log on its own register copy and draw context and captures the
 *    draws of blocks b with b % K == k (draw n is in block (n - 1) / ACUT_BLOCK) with the same core as A
 *    (p1_cap_core_x: layout, fetch, W2 indices into its IBD sub-ring, the pulled image into its GPD sub-ring, raw
 *    spans, A's program / texture part from the DRAWREF), into its own record ring.
 *  The recorder at a DRAWREF takes worker k's record of draw n (p1_r_dref) and runs today's DRAW body on it.
 *  The release frontier (cellGcmSys.c gcm_rel_*): a release op after draw n runs once every capture up to n is done
 *    (rsx_live_draw_acut_done: min over the workers of `next` - 1, at most A's END count); queued ops are run by a
 *    worker (cellGcm_acut_frontier_poll, try-lock only) or by A's drains (full capture barrier at pass end, 2D, flip,
 *    resync; per-op waits for an ACQUIRE or a full queue).
 */

extern void cellGcm_acut_frontier_poll(void);   /* cellGcmSys.c: run the queued releases that are ready (try-lock) */
extern int cellGcm_acut_frontier_ready(void);   /* cellGcmSys.c: a queued release is ready to run (a worker's sleep test) */
unsigned long long rsx_live_draw_acut_done(void);              /* below; cellGcmSys.c calls these */
void rsx_live_draw_acut_wait(unsigned long long n, int why);
static __declspec(thread) p1_acw* t_acw;        /* the worker this thread is (NULL: not a worker) */
static p1_fx s_fx_a = { .wf_fp_gen = 1 };       /* A's fetch memos / scratch while ACUT_W runs (sub-ring K) */
static p1_fx s_fx_v = { .wf_fp_gen = 1 };       /* ACUT_VERIFY's second capture on A (sub-ring K + 1: CPU scratch) */
static int s_acw_started, s_acw_bshift;
/* ACUT_VERIFY=1: A's second capture of each DRAWREF draw (its own copies of the register file and the draw context,
 * the record into a blob), queued to the recorder, which compares it with the worker's record. */
#define ACV_QN 4096u
typedef struct { u64 n; u8* rec; u8* img; u8* ib; u32 size, img_n, ib_n, pad; } p1_acv_e;
static struct {
    rsx_dispatch* R; draw_ctx* vdc; p1_vpm_t* vpm;   /* (not `dc`: rsx_live_draw.c's macro) */
    u8* scratch;                              /* sub-ring K + 1 (never seen by the GPU) */
    u8* blob; u32 cap, size;                  /* the record */
    u64 cur_n;
    int live; u32 dr_n;
    p1_cx cx;
    volatile long long n[P1S_N], gn[P1G_N], in[P1I_N], cn[P1C_N];   /* its counters (not printed) */
    p1_acv_e* q;
    P1_LINE volatile u64 qt;                  /* A pushes */
    P1_LINE volatile u64 qh;                  /* the recorder pops */
    int said, said_diff, said_gap;
} s_acv;

/* ------------------------------------------------------------ helpers */

static int acw_owner(u64 n) { return (int)(((n - 1u) >> s_acw_bshift) % (u64)s_acw.k); }
/* Worker k's first own draw after n. */
static u64 acw_next_own(int k, u64 n)
{
    const u64 K = (u64)s_acw.k, b = n >> s_acw_bshift;   /* the block of draw n + 1 */
    if ((int)(b % K) == k) return n + 1u;
    u64 nb = b - b % K + (u64)k;
    if (nb <= b) nb += K;
    return (nb << s_acw_bshift) + 1u;
}
/* The callers stored wpub (or queued a release) first; the worker sets `sleep` and then re-reads them. A store followed
 * by a load of another line may pass it on x86: the fence makes one side see the other (no lost wakeup). */
static void acw_wake_nf(p1_acw* W)
{
    if (W->ev && __atomic_load_n(&W->sleep, __ATOMIC_SEQ_CST) && InterlockedExchange(&W->sleep, 0)) {
        SetEvent(W->ev);
        s_acw.an[ACA_WAKES]++;
    }
}
static void acw_wake(p1_acw* W) { MemoryBarrier(); acw_wake_nf(W); }
static void acw_wake_all(void) { MemoryBarrier(); for (int k = 0; k < s_acw.k; k++) acw_wake_nf(&s_acw_w[k]); }
/* A's free space in the P1 ring: the recorder's release, or a worker's read position if lower. */
static u64 p1_rel_eff(void)
{
    u64 r = __atomic_load_n(&s_p1_ring.rel, __ATOMIC_ACQUIRE);
    if (__builtin_expect(g_acut_w_on, 0))
        for (int k = 0; k < s_acw.k; k++) {
            const u64 x = __atomic_load_n(&s_acw_w[k].rd, __ATOMIC_ACQUIRE);
            if (x < r) r = x;
        }
    return r;
}
/* A draw context continuing another's batch state (p1_a_start's copy; the buffers stay the target's own). */
static void acw_dc_copy(draw_ctx* x, const draw_ctx* a)
{
    x->n_arr = a->n_arr; memcpy(x->arr, a->arr, sizeof a->arr[0] * a->n_arr);
    x->n_idx = a->n_idx; memcpy(x->idx, a->idx, sizeof a->idx[0] * a->n_idx);
    x->n_packets = a->n_packets; x->fetch_ok = a->fetch_ok; x->n_verts = x->n_refs = 0;
    x->n_source_refs = 0; x->refs_remapped = 0; x->w2_idx = 0; x->n_cuts = 0; x->inl = NULL; x->inl_bytes = x->inl_stride = 0;
    x->p1_vsrc = NULL; x->p1_img = NULL; x->p1_gpd_va = 0; x->p1_ibd_va = 0;
}
/* A register copy continuing another (regs[], vp[], BEGIN/END state, the inline stream; no sinks). */
static void acw_rsx_copy(rsx_dispatch* x, const rsx_dispatch* a)
{
    memcpy(x->regs, a->regs, sizeof x->regs);
    memcpy(x->vp, a->vp, sizeof x->vp);
    x->in_begin_end = a->in_begin_end; x->current_primitive = a->current_primitive;
    x->inline_len = a->inline_len;
    if (a->inline_len && a->inline_len <= RSX_DSP_INLINE_MAX_BYTES) memcpy(x->inline_data, a->inline_data, a->inline_len);
}
static int acw_phys_cores(void)
{
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
    u8* buf = len ? (u8*)malloc(len) : NULL;
    int n = 0;
    if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore, (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)buf, &len))
        for (DWORD at = 0; at < len;) {
            const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* e = (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)(buf + at);
            if (!e->Size) break;
            if (e->Relationship == RelationProcessorCore) n++;
            at += e->Size;
        }
    free(buf);
    return n;
}

/* ------------------------------------------------- GPD / IBD sub-rings */

/* At gpdirect's creation (A, first P1 start): the ring in K + 1 sub-rings of the largest power of two <= cap / (K + 1);
 * sub K + 1 (ACUT_VERIFY) is CPU memory at offsets >= the ring's cap. */
static void p1_gsub_create(void)
{
    const int S = s_acw.k + 1;
    u64 sc = 1;
    while (sc * 2u <= s_p1_gpd.cap / (u64)S) sc *= 2u;
    s_acw.n_sub = S; s_acw.sub_cap = sc; s_acw.sub_shift = __builtin_ctzll(sc);
    for (int i = 0; i < S + 1 && i < P1_GSUB_N; i++) {
        p1_gsub* G = &s_p1_gsub[i];
        G->base = i < S ? (u64)i * sc : s_p1_gpd.cap;
        G->cap = sc; G->mask = sc - 1u;
        G->ev = CreateEventA(NULL, FALSE, FALSE, NULL);
        G->w = G->retired = 0; G->starved = 0; G->hw = 0; G->pushed = 0; G->qh = G->qn = 0;
        __atomic_store_n(&G->r_done, 0, __ATOMIC_SEQ_CST);
    }
    if (s_acw.verify) s_acv.scratch = (u8*)malloc((size_t)(sc + P1_GPD_SLACK));
    fprintf(stderr, "[acut] GPD / IBD ring in %d sub-rings of %llu MB (workers 0..%d, A's own captures %d)%s%c", S,
            (unsigned long long)(sc >> 20), s_acw.k - 1, s_acw.k, s_acw.verify ? ", verify scratch" : "", 10);
}
static u8* p1_gsub_map(u32 off)
{
    if ((u64)off >= s_p1_gpd.cap) return s_acv.scratch + ((u64)off - s_p1_gpd.cap);
    return s_p1_gpd.map + off;
}
/* The owner: the entries whose fence passed free their positions. Returns the oldest pending fence (0: none). */
static u64 p1_gsub_poll(p1_gsub* G)
{
    u64 oldest = 0;
    t_fx->gn[P1G_POLLS]++;
    AcquireSRWLockExclusive(&G->lk);
    if (G->qn) {
        const u64 done = g.fence ? g.fence->lpVtbl->GetCompletedValue(g.fence) : 0;
        while (G->qn && G->q[G->qh].fence <= done) {
            G->retired = G->q[G->qh].pos;
            G->qh = (G->qh + 1u) % P1_GPD_QN;
            G->qn--;
        }
        if (G->qn) oldest = G->q[G->qh].fence;
    }
    ReleaseSRWLockExclusive(&G->lk);
    return oldest;
}
/* p1_gpd_alloc on the thread's sub-ring (t_fx->gsub): the same rules on the sub's cap. A waits as today (publish,
 * window messages); a worker waits only on a fence already submitted, on the sub's event; the verify sub never fills. */
static int p1_gsub_alloc(u32 n, u32* off, u64* end)
{
    p1_fx* const fx = t_fx;
    volatile long long* const gn = fx->gn;
    p1_gsub* const G = &s_p1_gsub[fx->gsub];
    if (!n) { gn[P1G_FB_EMPTY]++; return 0; }
    const u64 sz = ((u64)n + P1_GPD_ALIGN - 1u) & ~(u64)(P1_GPD_ALIGN - 1u);
    if (sz > G->cap / 4u) { gn[P1G_FB_BIG]++; return 0; }
    u64 w = G->w;
    const u64 o = w & G->mask;
    if (o + sz > G->cap) w += G->cap - o;   /* never split an image */
    const u64 e = w + sz;
    if (fx->gsub == s_acw.k + 1) { G->w = e; *off = (u32)(G->base + (w & G->mask)); *end = e; return 1; }   /* verify */
    if ((G->w ^ e) & ~(G->cap / 16u - 1u)) p1_gsub_poll(G);
    if (e - G->retired > G->cap) {
        u64 oldest = p1_gsub_poll(G);
        if (e - G->retired > G->cap) {
            if (G->starved || !s_p1_gpd.wait_ms || !oldest) { gn[P1G_FB_FULL]++; return 0; }
            const LONGLONG t0 = p1_tsc(), lim = s_p1_cfg.qpf / 1000 * s_p1_gpd.wait_ms;
            if (t_p1_role == P1_ROLE_W) {
                while (e - G->retired > G->cap && p1_tsc() - t0 < lim) {
                    if (SUCCEEDED(g.fence->lpVtbl->SetEventOnCompletion(g.fence, oldest, G->ev))) WaitForSingleObject(G->ev, 1);
                    else SwitchToThread();
                    oldest = p1_gsub_poll(G);
                    if (!oldest) break;
                }
                if (t_acw) { t_acw->an[ACW_GPD_W_N]++; t_acw->an[ACW_GPD_W_T] += p1_tsc() - t0; }
            } else {   /* A: today's wait */
                p1_publish(P1_PUB_WAIT);
                while (e - G->retired > G->cap && p1_tsc() - t0 < lim) {
                    if (oldest && SUCCEEDED(g.fence->lpVtbl->SetEventOnCompletion(g.fence, oldest, G->ev))) {
                        if (MsgWaitForMultipleObjects(1, &G->ev, FALSE, 1, QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1) {
                            MSG msg;
                            PeekMessageA(&msg, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
                        }
                    } else p1_a_sleep(t0);
                    oldest = p1_gsub_poll(G);
                    if (!oldest) break;
                }
            }
            gn[P1G_W_T] += p1_tsc() - t0;
            gn[P1G_W_N]++;
            if (e - G->retired > G->cap) { G->starved = 1; gn[P1G_FB_FULL]++; return 0; }
        }
    }
    G->starved = 0;
    G->w = e;
    *off = (u32)(G->base + (w & G->mask));
    *end = e;
    const long long fl = (long long)(e - G->retired);
    if (fl > G->hw) G->hw = fl;
    return 1;
}
/* After Signal(v) (whoever submits): each GPU sub-ring the recorder moved since its last push gets (v, r_done). */
static void p1_gsub_signaled(u64 v)
{
    for (int i = 0; i < s_acw.n_sub; i++) {
        p1_gsub* G = &s_p1_gsub[i];
        const u64 pos = __atomic_load_n(&G->r_done, __ATOMIC_ACQUIRE);
        AcquireSRWLockExclusive(&G->lk);
        if (pos != G->pushed) {
            if (G->qn < P1_GPD_QN) {
                const u32 j = (G->qh + G->qn) % P1_GPD_QN;
                G->q[j].fence = v; G->q[j].pos = pos;
                G->qn++;
            } else {
                const u32 j = (G->qh + G->qn - 1u) % P1_GPD_QN;
                G->q[j].fence = v; G->q[j].pos = pos;
                s_p1_gn[P1G_COALESCE]++;
            }
            G->pushed = pos;
            s_p1_gn[P1G_SIGNALS]++;
        }
        ReleaseSRWLockExclusive(&G->lk);
    }
}
/* The recorder finished a GPD / IBD draw: its sub-ring's r_done (each sub's draws reach the recorder in order). */
static void p1_gsub_r_done(const p1_draw* d)
{
    const u64 e1 = (d->flags & P1_D_GPD) ? d->gpd_end : 0u, e2 = (d->flags & P1_D_IBD) ? d->ibd_end : 0u;
    const u32 off = (d->flags & P1_D_GPD) ? d->gpd_off : d->ibd_off;
    const int s = (int)((u64)off >> s_acw.sub_shift);
    if (s >= s_acw.n_sub) return;
    __atomic_store_n(&s_p1_gsub[s].r_done, e1 > e2 ? e1 : e2, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------ the worker */

/* p1_a_apply on a worker's register copy: the same seven cases, no movie test (A captures any draw that saw movie mode
 * itself), no s_p1_wa.live (P1_INL_LIVE is refused). */
static void p1_w_apply(rsx_dispatch* R, u32 method, u32 arg)
{
    method &= 0xFFFFCu;
    const u32 idx = method >> 2;
    if (idx >= RSX_DSP_NUM_REGS) return;
    R->regs[idx] = arg;
    const u8 k = s_p1_kind[idx];
    if (!k) return;
    switch (k) {
    case 1: p1_vtx_fold(R, method, arg); break;
    case 2: {
        const u32 lane = ((method - 0x0B80u) >> 2) & 3u;
        u32* load = &R->regs[0x1E9Cu >> 2];
        const u32 pos = *load * 4u + lane;
        if (pos < RSX_DSP_VP_WORDS) R->vp[pos] = arg;
        if (lane == 3) (*load)++;
        break;
    }
    case 3:
        if (arg) { R->in_begin_end = 1; R->current_primitive = arg; R->inline_len = 0; dc_reset(); }
        break;
    case 4:
        dc.n_packets++;
        if (dc.n_arr >= LD_DC_BATCHES) break;
        dc.arr[dc.n_arr].first = arg & 0xFFFFFFu; dc.arr[dc.n_arr].count = (arg >> 24) + 1u; dc.n_arr++;
        break;
    case 5:
        dc.n_packets++;
        if (dc.n_idx >= LD_DC_BATCHES) break;
        dc.idx[dc.n_idx].first = arg & 0xFFFFFFu; dc.idx[dc.n_idx].count = (arg >> 24) + 1u; dc.n_idx++;
        break;
    case 6:
        if (R->inline_len + 4u <= RSX_DSP_INLINE_MAX_BYTES) {
            u8* q = R->inline_data + R->inline_len;
            q[0] = (u8)(arg >> 24); q[1] = (u8)(arg >> 16); q[2] = (u8)(arg >> 8); q[3] = (u8)arg;
            R->inline_len += 4u;
        } else if (R->inline_len) { R->inline_len = 0; R->inline_dropped++; }
        break;
    default: break;
    }
}
/* A worker's record ring: n bytes at its write position once the recorder released them (it waits meanwhile, runs
 * ready releases, sleeps on its event; the recorder sets it when room_wait is up). */
static void p1_xw_room(p1_acw* W, u64 n)
{
    if (W->w + n - W->rel_seen <= W->cap) return;
    W->rel_seen = __atomic_load_n(&W->rel, __ATOMIC_ACQUIRE);
    if (W->w + n - W->rel_seen <= W->cap) return;
    const LONGLONG t0 = p1_tsc();
    for (;;) {
        InterlockedExchange(&W->room_wait, 1);
        W->rel_seen = __atomic_load_n(&W->rel, __ATOMIC_ACQUIRE);
        if (W->w + n - W->rel_seen <= W->cap) break;
        cellGcm_acut_frontier_poll();
        WaitForSingleObject(W->ev, 1);
    }
    InterlockedExchange(&W->room_wait, 0);
    W->an[ACW_ROOM_N]++; W->an[ACW_ROOM_T] += p1_tsc() - t0;
}
static u8* p1_xw_reserve(const p1_cx* cx, u32 n)
{
    if (cx->wr == P1_WR_V) {   /* ACUT_VERIFY: the blob */
        if (n > s_acv.cap) {
            u8* nb = (u8*)realloc(s_acv.blob, n);
            if (!nb) { fprintf(stderr, "[acut] verify: no memory for a %u-byte record%c", n, 10); abort(); }
            s_acv.blob = nb; s_acv.cap = n;
        }
        return s_acv.blob;
    }
    p1_acw* const W = cx->w;
    const u64 off = W->w & W->mask;
    if (off + n > W->cap) {
        const u32 pad = (u32)(W->cap - off);
        p1_xw_room(W, pad);
        p1_hdr* h = (p1_hdr*)(W->buf + off);
        h->op = P1_OP_PAD; h->size = pad; h->seq = 0;
        W->w += pad;
    }
    p1_xw_room(W, n);
    return W->buf + (W->w & W->mask);
}
/* The record of draw cur_n is complete: streaming / write-combined stores drained, then published to the recorder. */
static void p1_xw_commit(const p1_cx* cx, u8* p, u32 size)
{
    p1_hdr* h = (p1_hdr*)p;
    if (cx->wr == P1_WR_V) { h->op = P1_OP_DRAW; h->size = size; h->seq = s_acv.cur_n; s_acv.size = size; return; }
    p1_acw* const W = cx->w;
    h->op = P1_OP_DRAW; h->size = size; h->seq = W->cur_n;
    W->w += size;
    W->n[P1S_RECORDS]++; W->n[P1S_BYTES] += size;
    _mm_sfence();   /* the GPD / IBD sub-ring is write-combined memory (P1_GPNT: streaming stores) */
    __atomic_store_n(&W->pub, W->w, __ATOMIC_RELEASE);
    __atomic_store_n(&W->pub_n, W->cur_n, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_acw.r_wwait, __ATOMIC_SEQ_CST)) SetEvent(s_p1_ring.r_ev);
}
/* Worker W's own draw: the capture with A's DRAWREF, the checks, a SYNC hold. */
static void p1_acw_draw(p1_acw* W, const p1_dref* r)
{
    rsx_dispatch* const R = W->rsx;
    const u64 n = r->n;
    if (s_acw.verify) { W->an[ACW_REGS_N]++; if (p1_regs_hash(R) != r->rhash) W->an[ACW_REGS_BAD]++; }
    if (dc.n_arr != r->chk_arr || dc.n_idx != r->chk_idx || dc.n_packets != r->chk_pk) W->an[ACW_CHK_BAD]++;
    W->cur_n = n;
    const u32 fl = p1_cap_core_x(&W->cx, r->method, r->arg, r);
    W->an[ACW_DRAWS]++;
    const int wdraw = (fl & (P1_D_LIVE | P1_D_GP | P1_D_VERTS | P1_D_RAW)) != 0, adraw = (r->aflags & ACA_DRAWABLE) != 0;
    if (adraw && !wdraw) W->an[ACW_PRED_A]++;
    else if (!adraw && wdraw) {   /* the record has no program / textures: A captures everything itself from now */
        W->an[ACW_PRED_W]++;
        if (!InterlockedExchange(&s_acw.fatal, 1))
            fprintf(stderr, "[acut] FATAL: draw %llu drawable on worker %d, not by A's predicate: A captures every draw "
                            "itself from now%c", (unsigned long long)n, W->id, 10);
    }
    if (fl & P1_D_SYNC) {   /* the recorder reads guest memory for it: no release after n before it is done */
        const LONGLONG t0 = p1_tsc();
        InterlockedExchange(&s_acw.want_pub, 1);
        if (__atomic_load_n(&s_p1_ring.a_wait, __ATOMIC_SEQ_CST)) SetEvent(s_p1_ring.a_ev);
        while (__atomic_load_n(&s_acw.r_done_n, __ATOMIC_ACQUIRE) < n) {
            if (p1_tsc() - t0 < s_p1_cfg.qpf / 50000) { _mm_pause(); _mm_pause(); continue; }   /* ~20 us */
            InterlockedExchange(&W->sync_wait, 1);
            if (__atomic_load_n(&s_acw.r_done_n, __ATOMIC_SEQ_CST) >= n) break;
            WaitForSingleObject(W->ev, 2);
        }
        InterlockedExchange(&W->sync_wait, 0);
        W->an[ACW_SYNC_N]++; W->an[ACW_SYNC_T] += p1_tsc() - t0;
    }
}
/* A word batch of the log on the worker's register copy, in A's order (packets: their words one by one). */
static void p1_acw_mb(rsx_dispatch* R, const p1_hdr* h)
{
    const p1_mb* mb = (const p1_mb*)h;
    const u32* w = (const u32*)((const u8*)h + P1_MB_HEAD);
    for (u32 i = 0; i < mb->n;) {
        const u32 mm = w[2 * i], aa = w[2 * i + 1];
        if (mm & 0x80000000u) {
            const u32 type = (mm >> 26) & 3u, step = type == 0 ? 4u : 0u;
            const u32* d = w + 2 * i + 2;
            u32 m = mm & 0xFFFCu;
            for (u32 j = 0; j < aa; j++, m += step) p1_w_apply(R, m, d[j]);
            i += 1u + (aa + 1u) / 2u;
            continue;
        }
        p1_w_apply(R, mm, aa);
        i++;
    }
}
static DWORD WINAPI p1_acw_main(void* arg)
{
    p1_acw* const W = (p1_acw*)arg;
    const int k = W->id;
    t_p1_role = P1_ROLE_W;
    t_ld_dc = W->wdc;
    t_ld_rsx = W->rsx;
    t_fx = &W->fx;
    t_acw = W;
    if (W->lp >= 0) SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << W->lp);
    if (s_acw.prio) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    u64 rd = 0;
    for (;;) {
        /* Parked (A's stop, or before the first start). Only the worker writes `parked`: it clears it (a full fence) and
         * then reads `run` again, A stores `run` = 0 (SEQ_CST) and then reads `parked`, so a stop never takes a running
         * worker for a parked one. */
        if (!__atomic_load_n(&s_acw.run, __ATOMIC_ACQUIRE)) {
            if (!__atomic_load_n(&W->parked, __ATOMIC_ACQUIRE)) InterlockedExchange(&W->parked, 1);
            WaitForSingleObject(W->ev, 2);
            continue;
        }
        if (__atomic_load_n(&W->parked, __ATOMIC_ACQUIRE)) {
            InterlockedExchange(&W->parked, 0);
            if (!__atomic_load_n(&s_acw.run, __ATOMIC_SEQ_CST)) continue;
        }
        if (W->epoch != s_acw.epoch) { W->epoch = s_acw.epoch; rd = W->rd; }   /* a start: A set our state */
        if (__atomic_load_n(&s_acw.wpub, __ATOMIC_ACQUIRE) == rd) {
            const LONGLONG t0 = p1_tsc(), spin = s_p1_cfg.qpf * s_acw.spin_us / 1000000;
            for (u32 it = 0; __atomic_load_n(&s_acw.wpub, __ATOMIC_ACQUIRE) == rd && __atomic_load_n(&s_acw.run, __ATOMIC_ACQUIRE); it++) {
                if (!(it & 63u)) { cellGcm_acut_frontier_poll(); W->an[ACW_POLLS]++; }
                if (p1_tsc() - t0 < spin) { _mm_pause(); _mm_pause(); continue; }
                cellGcm_acut_frontier_poll();
                InterlockedExchange(&W->sleep, 1);
                InterlockedIncrement(&s_acw.n_sleep);
                /* (after the two full fences above: A stores wpub / the release queue's tail, fences, then reads
                 * `sleep` / n_sleep -- one side sees the other) */
                if (__atomic_load_n(&s_acw.wpub, __ATOMIC_SEQ_CST) == rd && __atomic_load_n(&s_acw.run, __ATOMIC_SEQ_CST) &&
                    !cellGcm_acut_frontier_ready()) {
                    W->an[ACW_SLEEPS]++;
                    WaitForSingleObject(W->ev, 2);
                } else _mm_pause();
                InterlockedExchange(&W->sleep, 0);
                InterlockedDecrement(&s_acw.n_sleep);
            }
            W->an[ACW_IDLE_T] += p1_tsc() - t0;
            continue;
        }
        const p1_hdr* h = (const p1_hdr*)(s_p1_ring.buf + (rd & s_p1_ring.mask));
        switch (h->op) {
        case P1_OP_MB: {
            const LONGLONG t0 = p1_tsc();
            p1_acw_mb(W->rsx, h);
            W->an[ACW_REPLAY_T] += p1_tsc() - t0;
            break;
        }
        case P1_OP_DRAW: {   /* A captured it itself: its END effects only */
            const p1_draw* d = (const p1_draw*)h;
            const u64 n = ++W->seen_n;
            if (d->pad3 != (u32)n) W->an[ACW_SEQ_BAD]++;
            p1_end_head(W->rsx, &W->live, 0);
            if (acw_owner(n) == k) {
                W->an[ACW_PASSED]++;
                __atomic_store_n(&W->next, acw_next_own(k, n), __ATOMIC_SEQ_CST);   /* (SEQ_CST: then a_wait is read) */
                if (__atomic_load_n(&s_p1_ring.a_wait, __ATOMIC_SEQ_CST)) SetEvent(s_p1_ring.a_ev);
                cellGcm_acut_frontier_poll();
            }
            break;
        }
        case P1_OP_DRAWREF: {
            const p1_dref* r = (const p1_dref*)h;
            const u64 n = ++W->seen_n;
            if (r->n != n) {
                W->an[ACW_SEQ_BAD]++;
                if (!InterlockedExchange(&s_acw.fatal, 1))
                    fprintf(stderr, "[acut] FATAL: worker %d expected draw %llu, the log has %llu%c", k,
                            (unsigned long long)n, (unsigned long long)r->n, 10);
                W->seen_n = r->n;
            }
            if (acw_owner(r->n) != k) { p1_end_head(W->rsx, &W->live, 0); break; }
            p1_acw_draw(W, r);
            __atomic_store_n(&W->next, acw_next_own(k, r->n), __ATOMIC_SEQ_CST);   /* (SEQ_CST: then a_wait is read) */
            if (__atomic_load_n(&s_p1_ring.a_wait, __ATOMIC_SEQ_CST)) SetEvent(s_p1_ring.a_ev);
            cellGcm_acut_frontier_poll();
            break;
        }
        default: break;   /* PAD, flips, presents, blits, resolves, flushes: no register effect */
        }
        rd += h->size;
        __atomic_store_n(&W->rd, rd, __ATOMIC_SEQ_CST);   /* A may wait on it (p1_space's room, a no-BEGIN capture) */
        if (__atomic_load_n(&s_p1_ring.a_wait, __ATOMIC_SEQ_CST)) SetEvent(s_p1_ring.a_ev);
    }
    return 0;
}

/* ------------------------------------------------------------ A */

/* p1_init (P1 on): ACUT_W and its switches; refusals print one line and leave ACUT_W off (the frontier stays S2). */
static void p1_acut_init(void)
{
    const int k = p1_env_int("ACUT_W", 0);
    if (k <= 0) return;
    s_acw.k = k > ACUT_WMAX ? ACUT_WMAX : k;
    static char whyb[96];
    const char* why = NULL;
    if (!s_p1_gpd.req)                 why = "needs P1_GPDIRECT=1 (the sub-rings are parts of its ring)";
    else if (s_p1_cfg.ck)              why = "P1_K=2 / P1_CL=1";
    else if (s_p1_gpc.n)               why = "P1_GPCOPY";
    else if (s_p1_cfg.verify)          why = "P1_VERIFY=1 (use ACUT_VERIFY=1)";
    else if (s_p1_cfg.inl_live)        why = "P1_INL_LIVE=1";
    else {
        /* fetch-path test modes with shared state, runtime toggles of fetch-path globals, and P1_RING_POISON (it
         * fills what the recorder released, which a worker may still read) */
        static const char* const off[] = { "F240_CUT_VERIFY", "WF_FPLAN_CHECK", "W2_IDX_VERIFY", "PE_PROF", "GW_AB",
                                           "W2_AB", "P1_RING_POISON" };
        for (u32 i = 0; i < sizeof off / sizeof off[0] && !why; i++) {
            const char* v = getenv(off[i]);
            if (v && v[0] == '1') why = off[i];
        }
    }
    s_acw.min_cores = p1_env_int("ACUT_MIN_CORES", 12);
    if (!why) {
        const int pc = acw_phys_cores();
        if (pc < s_acw.min_cores) {
            snprintf(whyb, sizeof whyb, "%d physical cores (ACUT_MIN_CORES=%d)", pc, s_acw.min_cores);
            why = whyb;
        }
    }
    if (why) { fprintf(stderr, "[acut] ACUT_W=%d off: %s (the frontier runs as S2)%c", k, why, 10); s_acw.k = 0; return; }
    int b = p1_env_int("ACUT_BLOCK", 32);
    if (b < 8) b = 8;
    if (b > 256) b = 256;
    b = 1 << (31 - __builtin_clz((unsigned)b));
    s_acw.block = b; s_acw_bshift = __builtin_ctz((unsigned)b);
    s_acw.lead = p1_env_int("ACUT_LEAD", 512);
    if (s_acw.lead < 2 * s_acw.k * b) s_acw.lead = 2 * s_acw.k * b;
    int wm = p1_env_int("ACUT_WRING_MB", 128);
    if (wm < s_p1_cfg.ring_mb / 2) wm = s_p1_cfg.ring_mb / 2;   /* a record of P1 ring cap / 4 must always fit */
    if (wm > 1024) wm = 1024;
    s_acw.wring_mb = 1 << (31 - __builtin_clz((unsigned)wm));
    if (s_acw.wring_mb < wm) s_acw.wring_mb <<= 1;
    s_acw.spin_us = p1_env_int("ACUT_SPIN_US", 20); if (s_acw.spin_us < 0) s_acw.spin_us = 0;
    s_acw.prio = p1_env_int("ACUT_PRIO", 0) == 1;
    s_acw.verify = p1_env_int("ACUT_VERIFY", 0);
    if (s_acw.verify < 0 || s_acw.verify > 2) s_acw.verify = 1;
    s_acw.restart_self = p1_env_int("ACUT_RESTART_SELF", 1) != 0;   /* default on: =0 hands them over (the cut count is a guess) */
    s_acw.no_restart = getenv("RSX_NO_RESTART") ? 1 : 0;   /* (the fetch's own reading) */
    for (int i = 0; i < ACUT_WMAX; i++) s_acw.pin_lps[i] = -1;
    { const char* e = getenv("ACUT_PIN_LPS");
      for (int i = 0; e && *e && i < ACUT_WMAX; i++) {
          s_acw.pin_lps[i] = atoi(e);
          while (*e && *e != ',') e++;
          if (*e == ',') e++;
      } }
    s_acw.on = 1;
    fprintf(stderr, "[acut] S3 ACUT_W=%d: capture workers, block %d draws, lead %d, worker ring %d MB, spin %d us%s%s%s%c",
            s_acw.k, s_acw.block, s_acw.lead, s_acw.wring_mb, s_acw.spin_us, s_acw.prio ? ", above normal" : "",
            s_acw.verify ? (s_acw.verify == 2 ? ", VERIFY=2 (records; source re-reads NOT implemented)" : ", VERIFY (records)") : "",
            s_acw.restart_self ? ", restart-enabled indexed draws on A" : ", restart-enabled indexed draws handed over (ACUT_RESTART_SELF=0)", 10);
}
/* The first P1 start, before gpdirect's ring is made: what could only be known now. */
static void p1_acut_check(void)
{
    s_acw.ready = 1;
    const char* why = NULL;
    if (g_ld_edge_wait)     why = "GPU-EDGE's early wait is set (g_ld_edge_wait)";
    else if (!g_acut_front) why = "the frontier is off (cellGcmSys.c did not read ACUT_W)";
    if (why) { fprintf(stderr, "[acut] ACUT_W=%d off: %s%c", s_acw.k, why, 10); s_acw.on = 0; }
}
/* P1 start (A; every worker parked): the workers continue A's register copy and log from here. */
static void p1_acut_start(void)
{
    if (!s_acw_started) {
        const char* why = NULL;
        if (!g_p1_gpd_on || !s_acw.n_sub) why = "no gpdirect ring";
        for (int k = 0; k < s_acw.k && !why; k++) {
            p1_acw* W = &s_acw_w[k];
            W->id = k;
            W->cap = (u64)s_acw.wring_mb << 20; W->mask = W->cap - 1u;
            W->buf = (u8*)VirtualAlloc(NULL, (SIZE_T)W->cap, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            W->rsx = (rsx_dispatch*)calloc(1, sizeof(rsx_dispatch));
            W->wdc = (draw_ctx*)calloc(1, sizeof(draw_ctx));
            W->vpm = (p1_vpm_t*)calloc(P1_VPM_N, sizeof(p1_vpm_t));
            W->ev = CreateEventA(NULL, FALSE, FALSE, NULL);
            if (!W->buf || !W->rsx || !W->wdc || !W->vpm || !W->ev) { why = "no memory for a worker"; break; }
            W->fx.wf_fp_gen = 1; W->fx.gsub = k; W->fx.in = W->in; W->fx.gn = W->gn; W->fx.cn = W->cn;
            W->cx.R = W->rsx; W->cx.n = W->n; W->cx.gn = W->gn; W->cx.in = W->in; W->cx.dr_n = &W->dr_n;
            W->cx.live = &W->live; W->cx.vpm = W->vpm; W->cx.wr = P1_WR_W; W->cx.w = W;
            W->lp = -1;
            const int lp = s_acw.pin_lps[k];
            if (lp >= 0) {
                DWORD_PTR pm = 0, sm = 0;
                GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm);
                const KAFFINITY bit = lp < 64 ? (KAFFINITY)1 << lp : 0;
                if (!bit || !(pm & bit)) fprintf(stderr, "[acut] worker %d: LP %d not in the process mask: not pinned%c", k, lp, 10);
                else if (s_p1_cfg.a_core & bit) fprintf(stderr, "[acut] worker %d: LP %d is A's core: not pinned%c", k, lp, 10);
                else if (lp == s_p1_cfg.pin_lp) fprintf(stderr, "[acut] worker %d: LP %d is the recorder's: not pinned%c", k, lp, 10);
                else { W->lp = lp; fprintf(stderr, "[acut] worker %d on LP %d%c", k, lp, 10); }
            } else if (!k) fprintf(stderr, "[acut] ACUT_PIN_LPS unset: the workers are not pinned%c", 10);
            W->parked = 1;   /* (here only: from now on only the worker writes it) */
            W->th = CreateThread(NULL, 4u << 20, p1_acw_main, W, 0, &W->tid);
            if (!W->th) why = "no worker thread";
        }
        if (!why && s_acw.verify) {
            s_acv.R = (rsx_dispatch*)calloc(1, sizeof(rsx_dispatch));
            s_acv.vdc = (draw_ctx*)calloc(1, sizeof(draw_ctx));
            s_acv.vpm = (p1_vpm_t*)calloc(P1_VPM_N, sizeof(p1_vpm_t));
            s_acv.q = (p1_acv_e*)calloc(ACV_QN, sizeof(p1_acv_e));
            if (!s_acv.R || !s_acv.vdc || !s_acv.vpm || !s_acv.q || !s_acv.scratch) why = "no memory for ACUT_VERIFY";
            s_acv.cx.R = s_acv.R; s_acv.cx.n = s_acv.n; s_acv.cx.gn = s_acv.gn; s_acv.cx.in = s_acv.in;
            s_acv.cx.dr_n = &s_acv.dr_n; s_acv.cx.live = &s_acv.live; s_acv.cx.vpm = s_acv.vpm; s_acv.cx.wr = P1_WR_V;
            s_acv.cx.w = NULL;
            s_fx_v.gsub = s_acw.k + 1; s_fx_v.in = s_acv.in; s_fx_v.gn = s_acv.gn; s_fx_v.cn = s_acv.cn;
        }
        if (why) {   /* nothing was allocated in the sub-rings yet: the whole ring is gpdirect's again */
            fprintf(stderr, "[acut] ACUT_W=%d off: %s%c", s_acw.k, why, 10);
            s_acw.on = 0;
            return;
        }
        s_fx_a.gsub = s_acw.k; s_fx_a.in = s_p1_in; s_fx_a.gn = s_p1_gn; s_fx_a.cn = s_p1_cn;
        s_acw_started = 1;
    }
    const u64 dn = g_acut_draw_n;
    for (int k = 0; k < s_acw.k; k++) {   /* parked: A writes their state, then `run` releases it */
        p1_acw* W = &s_acw_w[k];
        acw_rsx_copy(W->rsx, &s_p1_rsx);
        acw_dc_copy(W->wdc, &s_p1_wa.a_dc);
        W->live = 0;
        W->rd = s_p1_ring.w;
        W->seen_n = dn;
        __atomic_store_n(&W->next, acw_next_own(k, dn), __ATOMIC_RELEASE);
    }
    s_acw.wpub = s_p1_ring.w;
    s_acw.a_done_cache = dn;
    s_acw.movie_seen = 0;
    s_acw.want_pub = 0;
    s_acw.nb_w = -1;   /* A's draw context holds the last END's fetch state (the workers' copies start reset) */
    __atomic_store_n(&s_acw.r_done_n, dn, __ATOMIC_SEQ_CST);
    (void)p1_a_nowrite(&s_p1_rsx);   /* its init-once switch, on A before any worker */
    t_fx = &s_fx_a;
    __atomic_store_n(&g_acut_w_on, 1, __ATOMIC_SEQ_CST);
    s_acw.epoch++;
    __atomic_store_n(&s_acw.run, 1, __ATOMIC_SEQ_CST);
    for (int k = 0; k < s_acw.k; k++) SetEvent(s_acw_w[k].ev);
}
/* P1 stop (A): every capture done, then the workers park; the recorder merges the rest in p1_a_stop's drain. */
static void p1_acut_stop(void)
{
    rsx_live_draw_acut_wait(g_acut_draw_n, 7);
    __atomic_store_n(&s_acw.run, 0, __ATOMIC_SEQ_CST);
    for (int k = 0; k < s_acw.k; k++) {
        p1_acw* W = &s_acw_w[k];
        SetEvent(W->ev);
        while (!__atomic_load_n(&W->parked, __ATOMIC_ACQUIRE)) { SetEvent(W->ev); Sleep(0); }
    }
    __atomic_store_n(&g_acut_w_on, 0, __ATOMIC_SEQ_CST);
    t_fx = &s_fx_main;
}
/* A's drawable predicate from its register copy and batch lists only (no index / vertex bytes): certain = 0 when an
 * index batch is not mapped (A captures the draw itself). drawable is an upper bound of the fetch's answer: n_est =
 * every batch's count, no restart cuts (restarts can only lower it: *restart says the guess was optimistic). */
static void p1_acut_pred(rsx_dispatch* R, int* certain, int* drawable, int* restart)
{
    *certain = 1; *drawable = 0; *restart = 0;
    const u32 prim = R->current_primitive;
    int ix = 0;
    if (!rsx_vertex_topology_plan(prim, 1, &ix)) return;
    u64 n_est = 0;
    for (u32 i = 0; i < dc.n_arr; i++) n_est += dc.arr[i].count;
    for (u32 i = 0; i < dc.n_idx; i++) n_est += dc.idx[i].count;
    if (dc.n_idx) {
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(R, &ia);
        const u32 esz = ia.is_u32 ? 4u : 2u;
        for (u32 b = 0; b < dc.n_idx; b++) {
            const u64 start = (u64)ia.offset + (u64)dc.idx[b].first * esz, bytes = (u64)dc.idx[b].count * esz;
            if (!bytes) continue;
            if (start + bytes > 0x100000000ull || !guest_ptr(ia.location, (u32)start, (u32)bytes)) { *certain = 0; return; }
        }
        if (!s_acw.no_restart && rsx_dsp_restart_index_enabled(R, ia.is_u32)) {
            *restart = 1;
            if (s_acw.restart_self) { *certain = 0; return; }
        }
    }
    /* Every enabled attribute's elements map (the fetch's guest_ptr: an unmapped one can make it fail, and A's part
     * would then be taken for a draw today never sends). Array batches: from the lowest to the highest element (a
     * divider / modulo attribute from 0); indexed batches: their indices are not read here, only the base element is
     * checked. An inline stream is the record's own. Conservative: uncertain only costs A the capture. */
    if (!dc.inl && (dc.n_arr || dc.n_idx)) {
        u64 lo = ~0ull, hi = 0;
        for (u32 i = 0; i < dc.n_arr; i++) {
            if (!dc.arr[i].count) continue;
            const u64 f = dc.arr[i].first, l = f + dc.arr[i].count - 1u;
            if (f < lo) lo = f;
            if (l > hi) hi = l;
        }
        if (dc.n_idx) {
            const u64 bi = rsx_dsp_resolve_vertex_index(0, rsx_dsp_vertex_data_base_index(R));
            if (bi < lo) lo = bi;
            if (bi > hi) hi = bi;
        }
        if (lo <= hi) {
            const u64 base = rsx_dsp_vertex_data_base_offset(R);
            for (u32 i = 0; i < RSX_DSP_NUM_VERTEX_ATTR; i++) {
                rsx_dsp_vertex_attr a;
                rsx_dsp_get_vertex_attr(R, i, &a);
                if (!a.type || !a.size) continue;
                const u32 esz = rsx_vertex_attrib_size(a.type, a.size), st = a.stride ? a.stride : esz;
                const u64 l0 = a.frequency >= 2 ? 0u : lo;
                const u64 s0 = base + a.offset + l0 * st, bytes = (hi - l0) * st + esz;
                if (s0 + bytes > 0x100000000ull || !guest_ptr(a.location, (u32)s0, (u32)bytes)) { *certain = 0; return; }
            }
        }
    }
    if (!n_est) return;
    const u32 sr = dc.n_source_refs, nc = dc.n_cuts;
    dc.n_source_refs = n_est > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)n_est;
    dc.n_cuts = 0;
    const u32 n_tri = topology_index_count(prim);
    dc.n_source_refs = sr; dc.n_cuts = nc;
    *drawable = n_tri != 0;
}
/* ACUT_VERIFY: A's register file and draw context before the END, for the second capture. */
static void p1_acv_take(void)
{
    acw_rsx_copy(s_acv.R, &s_p1_rsx);
    acw_dc_copy(s_acv.vdc, &s_p1_wa.a_dc);
    s_acv.live = 0;
}
/* ACUT_VERIFY: the second capture of draw r->n on A (before its DRAWREF is committed, so the recorder always finds it),
 * with its GPU-ring bytes copied out of the scratch. */
static void p1_acv_capture(const p1_dref* r)
{
    draw_ctx* const dc0 = t_ld_dc;
    const rsx_dispatch* const rs0 = t_ld_rsx;
    p1_fx* const fx0 = t_fx;
    t_ld_dc = s_acv.vdc; t_ld_rsx = s_acv.R; t_fx = &s_fx_v;
    s_acv.cur_n = r->n; s_acv.size = 0;
    (void)p1_cap_core_x(&s_acv.cx, r->method, r->arg, r);
    t_ld_dc = dc0; t_ld_rsx = rs0; t_fx = fx0;
    if (!s_acv.size) return;
    P1_A_WAIT_UNTIL(s_acv.qt - __atomic_load_n(&s_acv.qh, __ATOMIC_ACQUIRE) < ACV_QN);
    p1_acv_e* e = &s_acv.q[s_acv.qt % ACV_QN];
    const p1_draw* vd = (const p1_draw*)s_acv.blob;
    memset(e, 0, sizeof *e);
    e->n = r->n; e->size = s_acv.size;
    e->rec = (u8*)malloc(s_acv.size);
    if (e->rec) memcpy(e->rec, s_acv.blob, s_acv.size);
    if ((vd->flags & P1_D_GPD) && vd->vbytes && (e->img = (u8*)malloc(vd->vbytes)) != NULL) {
        e->img_n = vd->vbytes;
        memcpy(e->img, p1_gsub_map(vd->gpd_off), vd->vbytes);
    }
    if ((vd->flags & P1_D_IBD) && vd->n_source_refs && (e->ib = (u8*)malloc((size_t)vd->n_source_refs * 2u)) != NULL) {
        e->ib_n = vd->n_source_refs * 2u;
        memcpy(e->ib, p1_gsub_map(vd->ibd_off), e->ib_n);
    }
    __atomic_store_n(&s_acv.qt, s_acv.qt + 1u, __ATOMIC_RELEASE);
}
/* END on A with capture workers (p1_a_end's divert; g_acut_draw_n already counts it). */
static void p1_acut_a_end(u32 method, u32 arg)
{
    rsx_dispatch* const R = &s_p1_rsx;
    const u64 n = g_acut_draw_n;
    p1_acw* const O = &s_acw_w[acw_owner(n)];
    p1_mb_close();
    const LONGLONG t0 = p1_tsc();
    const int nobegin = !R->in_begin_end;
    /* END without BEGIN: today's fetch continues the last END's state in the one draw context (the batches, the
     * references, the cuts, fetch_ok, the W2 staging). When that END was worker W's draw, W's context and fetch scratch
     * hold it: A captures this draw itself on them (and on W's sub-ring), once W has replayed the log up to here --
     * it then idles on wpub and touches neither until A's next record. W's own END replay of the DRAW record then adds
     * no inline batch (its stream is cleared here; A's END below makes that batch in W's context). */
    p1_acw* const NB = nobegin && s_acw.nb_w >= 0 ? &s_acw_w[s_acw.nb_w] : NULL;
    draw_ctx* const dc_a = t_ld_dc;
    p1_fx* const fx_a = t_fx;
    if (NB) {
        P1_A_WAIT_UNTIL(__atomic_load_n(&NB->rd, __ATOMIC_ACQUIRE) == s_p1_ring.w);   /* (publishes and wakes first) */
        NB->rsx->inline_len = 0;
        t_ld_dc = NB->wdc;
        t_fx = &NB->fx;
    }
    const u32 chk_arr = dc.n_arr, chk_idx = dc.n_idx, chk_pk = dc.n_packets;
    u64 rhash = 0;
    if (s_acw.verify) { rhash = p1_regs_hash(R); p1_acv_take(); }
    p1_end_head(R, &s_p1_wa.live, g_ld_movie_mode);
    int why = -1, certain = 1, drawable = 0, restart = 0;
    if (s_acw.fatal) why = ACA_SELF_FATAL;
    else if (nobegin) why = ACA_SELF_NOBEGIN;
    else if (s_acw.movie_seen || g_ld_movie_mode) why = ACA_SELF_MOVIE;
    else if (!dc.n_packets || p1_a_nowrite(R)) why = ACA_SELF_UNCAP;
    else {
        p1_acut_pred(R, &certain, &drawable, &restart);
        if (!certain) why = ACA_SELF_UNCERT;
    }
    s_acw.movie_seen = 0;
    if (why >= 0) {   /* today's capture on A, the END effects applied already; a DRAW record the workers pass */
        s_acw.an[why]++;
        (void)p1_cap_core_a(method, arg, 1);
        if (NB) { t_ld_dc = dc_a; t_fx = fx_a; }   /* (the fetch state stays W's: nb_w unchanged) */
        else if (!nobegin) s_acw.nb_w = -1;     /* A's context: reset at the BEGIN, this capture's state */
        if (__atomic_load_n(&s_acw.want_pub, __ATOMIC_ACQUIRE)) {   /* a worker's SYNC hold */
            InterlockedExchange(&s_acw.want_pub, 0);
            s_acw.an[ACA_WANTPUB]++;
            p1_publish(P1_PUB_SYNC);
        }
        __atomic_store_n(&s_acw.wpub, s_p1_ring.w, __ATOMIC_RELEASE);
        acw_wake(O);
        return;
    }
    s_acw.an[ACA_DREFS]++;
    if (restart) s_acw.an[ACA_N_RESTART]++;
    /* (before the lead cap's frontier reads: a fatal check's drain must wait for this draw too) */
    __atomic_store_n(&s_acw.last_dref_n, n, __ATOMIC_SEQ_CST);
    s_acw.nb_w = acw_owner(n);   /* its worker's context holds this END's fetch state */
    /* A's part: the program and the texture checks (today's lines, A's trackers), the "sent" marks now */
    const u32 sp = (u32)s_p1_cfg.split;
    const int timed = sp && (sp == 1u || (++s_p1_wa.dr_n % sp) == 0u);
    p1_draw d;
    memset(&d, 0, sizeof d);
    const u8* fp_bytes = NULL;
    p1_cap caps[RSX_DSP_NUM_TEXTURES + RSX_DSP_NUM_VERTEX_TEXTURES];
    const u8* cap_src[RSX_DSP_NUM_TEXTURES + RSX_DSP_NUM_VERTEX_TEXTURES];
    u8 cap_send[RSX_DSP_NUM_TEXTURES + RSX_DSP_NUM_VERTEX_TEXTURES];
    u32 n_caps = 0;
    u64 data_bytes = 0;
    if (drawable)
        fp_bytes = p1_a_texfp(R, &d, caps, cap_src, cap_send, &n_caps, &data_bytes, timed, (LONGLONG)sp, timed ? p1_tsc() : 0);
    for (u32 i = 0; i < n_caps; i++)
        if (cap_send[i]) {
            p1_tct_t* e = p1_tct_find(caps[i].loc, caps[i].off, caps[i].span);
            if (e) { e->sent = e->hash; e->sent_valid = 1; }
        }
    u32 dir[6] = { 0 }, dir_on = 0;
    if (drawable && s_p1_cfg.dir) {
        rsx_dsp_surface sf;
        rsx_dsp_get_surface(R, &sf);
        dir[0] = sf.color_location[0]; dir[1] = sf.color_offset[0]; dir[2] = ld_surface_key_pitch(&sf, 0);
        dir[3] = sf.clip_w; dir[4] = sf.clip_h; dir[5] = sf.color_format;
        dir_on = 1;
        s_p1_n[P1S_DIR_SENT]++;
    }
    /* the lead cap: at most ACUT_LEAD draws past the frontier */
    if (n - s_acw.a_done_cache > (u64)s_acw.lead) {
        s_acw.a_done_cache = rsx_live_draw_acut_done();
        if (n - s_acw.a_done_cache > (u64)s_acw.lead) {
            const LONGLONG tw = p1_tsc();
            __atomic_store_n(&s_acw.wpub, s_p1_ring.w, __ATOMIC_RELEASE);
            acw_wake_all();
            P1_A_WAIT_UNTIL(rsx_live_draw_acut_done() + (u64)s_acw.lead >= n);
            s_acw.a_done_cache = rsx_live_draw_acut_done();
            s_acw.an[ACA_LEAD_N]++; s_acw.an[ACA_LEAD_T] += p1_tsc() - tw;
        }
    }
    /* the DRAWREF */
    const u32 fpn = fp_bytes ? d.fp_size : 0u;
    const u32 size = P1_DREF_HEAD + P1_A16(fpn) + n_caps * (u32)sizeof(p1_dcap);
    u8* p = p1_reserve(size);
    p1_dref* r = (p1_dref*)p;
    memset(p + 16, 0, P1_DREF_HEAD - 16u);
    r->n = n; r->method = method; r->arg = arg;
    r->aflags = (drawable ? ACA_DRAWABLE : 0u) | ((d.flags & P1_D_SYNC) ? ACA_SYNC : 0u) | (restart ? ACA_RESTART : 0u);
    r->why = d.why;
    r->fp_kind = d.fp_kind; r->fp_loc = d.fp_loc; r->fp_off = d.fp_off; r->fp_size = d.fp_size; r->fp_slot = d.fp_slot;
    r->fp_new = fpn ? d.fp_new : 0u;
    u32 o = P1_DREF_HEAD;
    r->o_fp = o;
    if (fpn) { memcpy(p + o, fp_bytes, fpn); o += P1_A16(fpn); }
    r->o_caps = o; r->n_caps = n_caps;
    p1_dcap* dcp = (p1_dcap*)(p + o);
    for (u32 i = 0; i < n_caps; i++) { dcp[i].cap = caps[i]; dcp[i].src = cap_src[i]; dcp[i].send = cap_send[i]; dcp[i].pad = 0; }
    r->dir_on = dir_on; memcpy(r->dir, dir, sizeof r->dir);
    r->chk_arr = chk_arr; r->chk_idx = chk_idx; r->chk_pk = chk_pk;
    r->rhash = rhash; r->t_walk = (u64)t0;
    if (s_acw.verify) p1_acv_capture(r);
    p1_commit(p, P1_OP_DRAWREF, size);
    __atomic_store_n(&s_acw.wpub, s_p1_ring.w, __ATOMIC_RELEASE);
    acw_wake(O);
    s_p1_ring.pub_draws++;
    s_p1_ring.pub_bulk += P1_A16(fpn);   /* (its program bytes: payload, as today's record) */
    if (__atomic_load_n(&s_acw.want_pub, __ATOMIC_ACQUIRE)) {
        InterlockedExchange(&s_acw.want_pub, 0);
        s_acw.an[ACA_WANTPUB]++;
        p1_publish(P1_PUB_SYNC);
    } else p1_publish_chunk();
    const LONGLONG te = p1_tsc();
    s_p1_n[P1S_T_CAP] += te - t0;
    s_acw.an[ACA_T] += te - t0;
    s_acw.an[ACA_DREF_BYTES] += size;
}

/* ------------------------------------------------- the frontier's side */

/* Every capture up to the returned draw is done (min over the workers of `next` - 1, at most A's END count). */
unsigned long long rsx_live_draw_acut_done(void)
{
    const u64 dn = g_acut_draw_n;
    if (!g_acut_w_on || __atomic_load_n(&s_acw.fatal_done, __ATOMIC_ACQUIRE)) return dn;
    u64 m = ~0ull;
    for (int k = 0; k < s_acw.k; k++) {
        const u64 x = __atomic_load_n(&s_acw_w[k].next, __ATOMIC_ACQUIRE);
        if (x < m) m = x;
    }
    const u64 d = m - 1u < dn ? m - 1u : dn;
    /* After a failed check A captures every draw itself (at its END). Once the workers finished the last draw A
     * handed out, A's END count is the frontier: it no longer depends on the workers. Only A decides it: A sets
     * last_dref_n before any frontier read of a draw it hands out, and having seen `fatal` it hands out no more. */
    if (__builtin_expect(s_acw.fatal, 0) && t_p1_role == P1_ROLE_A &&
        d >= __atomic_load_n(&s_acw.last_dref_n, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&s_acw.fatal_done, 1, __ATOMIC_RELEASE);
        return dn;
    }
    return d;
}
/* A: the value as A last read it (no cross-core reads on the release fast path). */
unsigned long long rsx_live_draw_acut_done_cached(void)
{
    return g_acut_w_on ? s_acw.a_done_cache : g_acut_draw_n;
}
/* A: wait until every capture up to n is done. Publishes first (the workers need the log; the recorder the records)
 * and serves window messages while it waits (P1_A_WAIT_UNTIL). why: GREL_DR_* (cellGcmSys.c), 7 = P1 stop. */
void rsx_live_draw_acut_wait(unsigned long long n, int why)
{
    if (!g_acut_w_on) return;
    if (t_p1_role != P1_ROLE_A) {   /* (not expected: only A walks while P1 runs) the workers finish what is published */
        while (g_acut_w_on && rsx_live_draw_acut_done() < n) SwitchToThread();
        return;
    }
    if (rsx_live_draw_acut_done() >= n) { s_acw.a_done_cache = rsx_live_draw_acut_done(); return; }
    const LONGLONG t0 = p1_tsc();
    p1_mb_close();
    __atomic_store_n(&s_acw.wpub, s_p1_ring.w, __ATOMIC_RELEASE);
    acw_wake_all();
    P1_A_WAIT_UNTIL(rsx_live_draw_acut_done() >= n);
    s_acw.a_done_cache = rsx_live_draw_acut_done();
    s_acw.an[ACA_BAR_N + (why & 7)]++;
    s_acw.an[ACA_BAR_T + (why & 7)] += p1_tsc() - t0;
}
/* A queued a release while every worker sleeps: wake the one that owns its draw. */
void rsx_live_draw_acut_wake(unsigned long long n)
{
    if (!g_acut_w_on || __atomic_load_n(&s_acw.n_sleep, __ATOMIC_ACQUIRE) < s_acw.k) return;
    acw_wake(&s_acw_w[acw_owner(n ? n : 1u)]);
}

/* ------------------------------------------------------------ the recorder */

/* ACUT_VERIFY: streaming-load compare fallback if the custom WRITE_BACK heap was not available. */
__attribute__((target("sse4.1"))) static int p1_acv_wc_cmp(const u8* wc, const u8* wb, size_t n)
{
    while (n && ((uintptr_t)wc & 15u)) {
        if (*wc != *wb) return 1;
        wc++; wb++; n--;
    }
    while (n >= 16u) {
        const __m128i a = _mm_stream_load_si128((const __m128i*)wc);
        const __m128i b = _mm_loadu_si128((const __m128i*)wb);
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(a, b)) != 0xFFFF) return 1;
        wc += 16; wb += 16; n -= 16;
    }
    while (n--) {
        if (*wc != *wb) return 1;
        wc++; wb++;
    }
    return 0;
}
static int p1_acv_ring_cmp(const u8* rp, const u8* ref, size_t n)
{
    return s_acw.wb_ring ? memcmp(rp, ref, n) != 0 : p1_acv_wc_cmp(rp, ref, n);
}
/* ACUT_VERIFY: which part of the record byte `off` is in; *gap = 1 for the A16 alignment gaps nobody writes. */
static const char* p1_acv_where(const p1_draw* d, u32 off, u32* rel, int* gap)
{
    const u8* b = (const u8*)d; *gap = 0;
    if (off >= d->o_caps) {
        const p1_cap* pc = (const p1_cap*)(b + d->o_caps);
        const u32 ce = d->o_caps + d->n_caps * (u32)sizeof(p1_cap);
        if (off < ce) { *rel = (off - d->o_caps) % (u32)sizeof(p1_cap); return "p1_cap"; }
        for (u32 i = 0; i < d->n_caps; i++)
            if ((pc[i].flags & P1_CAP_DATA) && off >= pc[i].o_data && off < pc[i].o_data + P1_A16(pc[i].span)) {
                *rel = off - pc[i].o_data; *gap = *rel >= pc[i].span; return "cap data";
            }
        *rel = off - ce; return "after caps";
    }
    if (off >= d->o_fp) { *rel = off - d->o_fp; *gap = *rel >= d->fp_size; return "fp bytes"; }
    if (off >= d->o_verts) {
        *rel = off - d->o_verts;
        if (d->flags & P1_D_RAW) {
            const p1_rv* rv = (const p1_rv*)(b + d->o_rv);
            const rsx_vertex_fetch_attr* at = (const rsx_vertex_fetch_attr*)(b + d->o_rv + P1_RV_HEAD);
            *gap = 1;
            for (u32 s = 0; s < rv->n_attr && s < RSX_DSP_NUM_VERTEX_ATTR; s++) {
                if (rv->span_off[s] == ~0u) continue;
                const u64 len = (u64)(at[s].stable_last - at[s].stable_first) * at[s].stride + at[s].elem_size;
                if (*rel >= rv->span_off[s] && *rel < rv->span_off[s] + len) { *gap = 0; break; }
            }
            return "raw span";
        }
        *gap = *rel >= d->vbytes; return "verts/image";
    }
    if (off >= d->o_rv) {
        const p1_rv* rv = (const p1_rv*)(b + d->o_rv);
        *rel = off - d->o_rv;
        if (*rel < P1_RV_HEAD) return "p1_rv head";
        if (rv->o_refs && off >= rv->o_refs) {
            *rel = off - rv->o_refs;
            *gap = *rel >= d->n_refs * (u32)sizeof(rsx_vertex_ref);
            return "rv refs";
        }
        *rel = (*rel - P1_RV_HEAD) % (u32)sizeof(rsx_vertex_fetch_attr);
        return "rv fetch_attr";
    }
    if (off >= d->o_gp) { *rel = off - d->o_gp; return *rel < P1_GP_HEAD ? "p1_gp head" : "gp fetch_attr"; }
    if (off >= d->o_cuts) { *rel = off - d->o_cuts; *gap = *rel >= d->n_cuts * 4u; return "cuts"; }
    *rel = off - d->o_occ;
    u32 occ_len = 0;
    if (d->refs_remapped && (d->flags & (P1_D_GP | P1_D_VERTS | P1_D_RAW))) {
        if (d->flags & P1_D_W2IDX)
            occ_len = ((d->flags & P1_D_IBD) && !s_p1_acut.ibd_verify) ? 0u : d->n_source_refs * 2u;
        else
            occ_len = d->n_source_refs * 4u;
    }
    *gap = *rel >= occ_len;
    return "occ/w2 idx";
}
/* ACUT_VERIFY: worker record wd of draw n against A's second capture. */
static void p1_acv_compare(u64 n, const p1_draw* wd)
{
    p1_acv_e* e = NULL;
    for (;;) {
        const u64 qt = __atomic_load_n(&s_acv.qt, __ATOMIC_ACQUIRE);
        if (s_acv.qh == qt) { s_acw.rn[ACR_V_MISS]++; return; }
        e = &s_acv.q[s_acv.qh % ACV_QN];
        if (e->n >= n) break;
        free(e->rec); free(e->img); free(e->ib);
        __atomic_store_n(&s_acv.qh, s_acv.qh + 1u, __ATOMIC_RELEASE);
        s_acw.rn[ACR_V_MISS]++;
    }
    if (e->n != n || !e->rec) { s_acw.rn[ACR_V_MISS]++; return; }
    const p1_draw* vd = (const p1_draw*)e->rec;
    p1_draw a = *wd, b = *vd;
    memset(&a.h, 0, sizeof a.h); memset(&b.h, 0, sizeof b.h);
    a.gpd_off = b.gpd_off = 0; a.gpd_end = b.gpd_end = 0; a.ibd_off = b.ibd_off = 0; a.ibd_end = b.ibd_end = 0;
    a.gpc_end = b.gpc_end = 0; a.pad3 = b.pad3 = 0;
    int what = 0;
    if (memcmp(&a, &b, sizeof a) != 0 || wd->h.size != e->size) { s_acw.rn[ACR_V_SHAPE]++; what = 1; }
    else {
        if (memcmp((const u8*)wd + P1_DRAW_HEAD, e->rec + P1_DRAW_HEAD, e->size - P1_DRAW_HEAD) != 0) {
            const u8* x = (const u8*)wd; const u8* y = e->rec;
            u32 real = 0, gaps = 0, first = 0, rel = 0; int gf = 0; const char* fw = NULL;
            for (u32 i = P1_DRAW_HEAD; i < e->size; i++) {
                if (x[i] == y[i]) continue;
                u32 r = 0; int g = 0; const char* w = p1_acv_where(wd, i, &r, &g);
                if (g) gaps++; else real++;
                if (!fw || (!g && gf)) { fw = w; first = i; rel = r; gf = g; }   /* first real mismatch wins */
            }
            if (real) { s_acw.rn[ACR_V_BAD]++; what = 2; } else s_acw.rn[ACR_V_GAP]++;
            if ((real && s_acv.said_diff < 8) || (!real && s_acv.said_gap < 4)) {
                if (real) s_acv.said_diff++; else s_acv.said_gap++;
                fprintf(stderr, "[acut] verify: draw %llu first diff at +%u = %s +%u (%s): W %02X A %02X; real %u, gap %u%c",
                        (unsigned long long)n, first, fw ? fw : "?", rel, gf ? "A16 gap" : "content",
                        x[first], y[first], real, gaps, 10);
                const u32 h0 = first >= 4u ? first - 4u : P1_DRAW_HEAD;
                const u32 h1 = h0 + 16u <= e->size ? h0 + 16u : e->size;
                char hw[64], ha[64]; int pw = 0, pa = 0;
                for (u32 j = h0; j < h1; j++) {
                    pw += snprintf(hw + pw, sizeof hw - (size_t)pw, " %02X", x[j]);
                    pa += snprintf(ha + pa, sizeof ha - (size_t)pa, " %02X", y[j]);
                }
                fprintf(stderr, "[acut] verify:   +%u W:%s | A:%s%c", h0, hw, ha, 10);
            }
        }
        int ring = 0;
        if ((wd->flags & P1_D_GPD) && e->img) {   /* the groups (+ 32 zero bytes) and the constants, not the gaps */
            const p1_gp* gb = (const p1_gp*)((const u8*)wd + wd->o_gp);
            const u8* gw = p1_gsub_map(wd->gpd_off);
            for (u32 i = 0; i < gb->n_grp && i < RSX_DSP_NUM_VERTEX_ATTR + 1u && !ring; i++) {
                u64 a0 = gb->grp_dst[i], l = (u64)gb->grp_bytes[i] + 32u;
                if (a0 >= e->img_n) continue;
                if (a0 + l > e->img_n) l = e->img_n - a0;
                ring = p1_acv_ring_cmp(gw + a0, e->img + a0, (size_t)l);
            }
            if (!ring && gb->n_const && gb->const_at < e->img_n) {
                u64 l = 16ull * gb->n_const;
                if (gb->const_at + l > e->img_n) l = e->img_n - gb->const_at;
                ring = p1_acv_ring_cmp(gw + gb->const_at, e->img + gb->const_at, (size_t)l);
            }
        }
        if (!ring && (wd->flags & P1_D_IBD) && e->ib)
            ring = p1_acv_ring_cmp(p1_gsub_map(wd->ibd_off), e->ib, e->ib_n);
        if (ring) { s_acw.rn[ACR_V_RING]++; if (!what) what = 3; }
    }
    s_acw.rn[ACR_V_N]++;
    if (what && s_acv.said < 8) {
        s_acv.said++;
        fprintf(stderr, "[acut] verify: draw %llu %s (flags %X / %X, verts %u / %u, refs %u / %u, vbytes %u / %u, size %u / %u)%c",
                (unsigned long long)n, what == 1 ? "record shape differs" : what == 2 ? "record bytes differ" : "GPU-ring bytes differ",
                wd->flags, vd->flags, wd->n_verts, vd->n_verts, wd->n_source_refs, vd->n_source_refs, wd->vbytes, vd->vbytes,
                wd->h.size, e->size, 10);
    }
    free(e->rec); free(e->img); free(e->ib);
    __atomic_store_n(&s_acv.qh, s_acv.qh + 1u, __ATOMIC_RELEASE);
}
/* A DRAWREF: worker k's record of draw n (it waits for it), today's DRAW body on it, then its ring room and the SYNC
 * holds are released. */
static void p1_r_dref(const p1_dref* r)
{
    const u64 n = r->n;
    p1_acw* const W = &s_acw_w[acw_owner(n)];
    if (__atomic_load_n(&W->pub_n, __ATOMIC_ACQUIRE) < n) {
        const LONGLONG t0 = p1_tsc(), spin = s_p1_cfg.qpf * s_p1_cfg.spin_us / 1000000;
        while (__atomic_load_n(&W->pub_n, __ATOMIC_ACQUIRE) < n) {
            if (p1_tsc() - t0 < spin) { _mm_pause(); _mm_pause(); _mm_pause(); _mm_pause(); continue; }
            InterlockedExchange(&s_acw.r_wwait, 1);
            if (__atomic_load_n(&W->pub_n, __ATOMIC_SEQ_CST) >= n) { InterlockedExchange(&s_acw.r_wwait, 0); break; }
            WaitForSingleObject(s_p1_ring.r_ev, 2);
            InterlockedExchange(&s_acw.r_wwait, 0);
        }
        s_acw.rn[ACR_WAIT_N]++; s_acw.rn[ACR_WAIT_T] += p1_tsc() - t0;
    }
    u64 rrd = W->rrd;
    const u64 pub = __atomic_load_n(&W->pub, __ATOMIC_ACQUIRE);
    const p1_hdr* h = (const p1_hdr*)(W->buf + (rrd & W->mask));
    while (h->op == P1_OP_PAD && rrd < pub) { rrd += h->size; h = (const p1_hdr*)(W->buf + (rrd & W->mask)); }
    if (h->op != P1_OP_DRAW || h->seq != n || rrd >= pub) {
        /* Not draw n: skip the older records (and PADs) up to pub; a later draw's record stays for its DRAWREF. */
        const u64 at0 = rrd;
        while (rrd < pub && (h->op == P1_OP_PAD || (h->op == P1_OP_DRAW && h->seq < n))) {
            rrd += h->size; h = (const p1_hdr*)(W->buf + (rrd & W->mask));
        }
        const int found = rrd < pub && h->op == P1_OP_DRAW && h->seq == n;
        s_acw.rn[ACR_SEQ_BAD]++;
        if (!found) {
            /* draw n is lost (counted, must be 0); release what was skipped, let its SYNC hold / room waiters go */
            if (!(rrd < pub && h->op == P1_OP_DRAW && h->seq > n)) rrd = pub;
            if (!InterlockedExchange(&s_acw.fatal, 1))
                fprintf(stderr, "[acut] FATAL: worker %d has no record of draw %llu (at %llu: op %u seq %llu): draw lost, A "
                                "captures every draw itself from now%c", W->id, (unsigned long long)n,
                        (unsigned long long)(at0 & W->mask), ((const p1_hdr*)(W->buf + (at0 & W->mask)))->op,
                        (unsigned long long)((const p1_hdr*)(W->buf + (at0 & W->mask)))->seq, 10);
            W->rrd = rrd;
            __atomic_store_n(&W->rel, rrd, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&W->room_wait, __ATOMIC_SEQ_CST)) { SetEvent(W->ev); s_acw.rn[ACR_ROOM_WAKES]++; }
            __atomic_store_n(&s_acw.r_done_n, n, __ATOMIC_SEQ_CST);
            SetEvent(W->ev);   /* (a SYNC hold of draw n, unconditionally) */
            return;
        }
    }
    /* ACUT_VERIFY first: p1_r_drawrec ends the record's GPD / IBD sub-ring use (the worker may reuse that space) */
    if (s_acw.verify) p1_acv_compare(n, (const p1_draw*)h);
    p1_r_drawrec((const p1_draw*)h);
    s_acw.rn[ACR_MERGED]++;
    rrd += h->size;
    W->rrd = rrd;
    __atomic_store_n(&W->rel, rrd, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&W->room_wait, __ATOMIC_SEQ_CST)) { SetEvent(W->ev); s_acw.rn[ACR_ROOM_WAKES]++; }
    __atomic_store_n(&s_acw.r_done_n, n, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&W->sync_wait, __ATOMIC_SEQ_CST)) { SetEvent(W->ev); s_acw.rn[ACR_SYNC_WAKES]++; }
}

/* ------------------------------------------------------------ [acut] */

static void p1_acut_stats(double pf, long long wall_ms)
{
    static long long la[ACA_N], lr[ACR_N], lw[ACUT_WMAX][ACW_N], lwc[ACUT_WMAX], lwd[ACUT_WMAX];
    long long a[ACA_N], r[ACR_N], w[ACUT_WMAX][ACW_N], wc[ACUT_WMAX], wd[ACUT_WMAX];
    for (int i = 0; i < ACA_N; i++) { const long long x = s_acw.an[i]; a[i] = x - la[i]; la[i] = x; }
    for (int i = 0; i < ACR_N; i++) { const long long x = s_acw.rn[i]; r[i] = x - lr[i]; lr[i] = x; }
    for (int k = 0; k < s_acw.k; k++) {
        for (int i = 0; i < ACW_N; i++) { const long long x = s_acw_w[k].an[i]; w[k][i] = x - lw[k][i]; lw[k][i] = x; }
        { const long long x = s_acw_w[k].n[P1S_T_CAP]; wc[k] = x - lwc[k]; lwc[k] = x; }
        { const long long x = s_acw_w[k].n[P1S_GPBYTES] + s_acw_w[k].n[P1S_RAWBYTES] + s_acw_w[k].n[P1S_TEX_BYTES] +
                              s_acw_w[k].n[P1S_VTEX_BYTES] + s_acw_w[k].gn[P1G_BYTES] + s_acw_w[k].in[P1I_BYTES];
          wd[k] = x - lwd[k]; lwd[k] = x; }
    }
    (void)wall_ms;
    const double ms = s_p1_cfg.qpf ? 1000.0 / (double)s_p1_cfg.qpf : 0.0;
    static const char* const bn[8] = { "pass", "2d", "acq", "full", "resync", "flip", "occl", "stop" };
    char bl[400];
    int o = 0;
    for (int i = 0; i < 8; i++)
        o += snprintf(bl + o, sizeof bl - (size_t)o, " %s %lld/%.1fms", bn[i], a[ACA_BAR_N + i], (double)a[ACA_BAR_T + i] * ms);
    fprintf(stderr, "[acut] per 5s: K=%d block %d lead %d%s; A: capture %.2f ms/f, DRAWREFs %.0f/f (%.1f KB/f), self %.1f/f "
                    "(uncertain %.1f, not captured %.1f, movie %.1f, no BEGIN %lld, after a fatal check %lld), restart-guessed "
                    "%.1f/f, lead waits %lld / %.1f ms, SYNC publishes %lld, wakes %lld; capture barriers%s%c",
            s_acw.k, s_acw.block, s_acw.lead, s_acw.fatal ? " FATAL (A captures everything)" : "",
            (double)a[ACA_T] * ms * pf, (double)a[ACA_DREFS] * pf, (double)a[ACA_DREF_BYTES] / 1024.0 * pf,
            (double)(a[ACA_SELF_UNCAP] + a[ACA_SELF_MOVIE] + a[ACA_SELF_NOBEGIN] + a[ACA_SELF_UNCERT] + a[ACA_SELF_FATAL]) * pf,
            (double)a[ACA_SELF_UNCERT] * pf, (double)a[ACA_SELF_UNCAP] * pf, (double)a[ACA_SELF_MOVIE] * pf,
            a[ACA_SELF_NOBEGIN], a[ACA_SELF_FATAL], (double)a[ACA_N_RESTART] * pf, a[ACA_LEAD_N], (double)a[ACA_LEAD_T] * ms,
            a[ACA_WANTPUB], a[ACA_WAKES], bl, 10);
    long long pa = 0, pw = 0, rb = 0, rn = 0, cb = 0, sb = 0;
    for (int k = 0; k < s_acw.k; k++) {
        const p1_acw* W = &s_acw_w[k];
        pa += w[k][ACW_PRED_A]; pw += w[k][ACW_PRED_W]; rb += w[k][ACW_REGS_BAD]; rn += w[k][ACW_REGS_N];
        cb += w[k][ACW_CHK_BAD]; sb += w[k][ACW_SEQ_BAD];
        const double busy = (double)wc[k] * ms;
        fprintf(stderr, "[acut] worker %d (LP %d): draws %.0f/f (A captured %lld of its own), busy %.2f ms/f, replay %.2f ms/f, "
                        "idle %.0f ms, copied %.1f MB/f (%.1f GB/s busy), room waits %lld / %.1f ms, GPD waits %lld / %.1f ms, "
                        "sync holds %lld / %.1f ms, sleeps %lld, frontier polls %lld%c",
                k, W->lp, (double)w[k][ACW_DRAWS] * pf, w[k][ACW_PASSED], busy * pf, (double)w[k][ACW_REPLAY_T] * ms * pf,
                (double)w[k][ACW_IDLE_T] * ms, (double)wd[k] / 1048576.0 * pf,
                busy > 0.0 ? (double)wd[k] / 1073741824.0 / (busy / 1000.0) : 0.0, w[k][ACW_ROOM_N],
                (double)w[k][ACW_ROOM_T] * ms, w[k][ACW_GPD_W_N], (double)w[k][ACW_GPD_W_T] * ms, w[k][ACW_SYNC_N],
                (double)w[k][ACW_SYNC_T] * ms, w[k][ACW_SLEEPS], w[k][ACW_POLLS], 10);
    }
    fprintf(stderr, "[acut] recorder: W-waits %lld / %.2f ms/f, merged %lld, room wakes %lld, sync wakes %lld; checks (must be "
                    "0): seq bad %lld (recorder) / %lld (workers), pred bad A drew %lld / W drew %lld, batch-count diffs %lld, "
                    "regs bad %lld of %lld%s (fetch counters approximate: shared, several writers)%c",
            r[ACR_WAIT_N], (double)r[ACR_WAIT_T] * ms * pf, r[ACR_MERGED], r[ACR_ROOM_WAKES], r[ACR_SYNC_WAKES], r[ACR_SEQ_BAD],
            sb, pa, pw, cb, rb, rn, s_acw.verify ? "" : " (ACUT_VERIFY off)", 10);
    if (s_acw.verify)
        fprintf(stderr, "[acut] verify: records %lld checked, bad %lld (gap-only %lld), GPU-ring bytes bad %lld, shape diffs %lld, missing %lld%c",
                r[ACR_V_N], r[ACR_V_BAD], r[ACR_V_GAP], r[ACR_V_RING], r[ACR_V_SHAPE], r[ACR_V_MISS], 10);
}
