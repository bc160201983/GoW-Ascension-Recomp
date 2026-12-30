/*
 * rsx_p1.inc -- fps240 P1 step 2 (2026-12-05): P1=1 with P1_K=1 (default off). Thread A (the FIFO walker) + one
 * recorder thread. Included at the end of rsx_live_draw.c (it uses its statics); rsx_p1_decl.inc has the part needed
 * earlier. Design: ascension host/fps240/p1/DESIGN.md sections 2-6 ("Step 2"). Pattern: WALK_PIPE
 * (work/ps3kit-walkpipe rsx_walk_pipe.inc), with the changes the design asks for:
 *
 *  A (the walker, the same thread as before) does what the guest can see, where it did it, and every guest read a
 *    draw needs. It does NOT dispatch: each word goes into a raw register copy (s_p1_rsx: regs[], the vertex-constant
 *    fold, the program upload with its load pointer, BEGIN/END and the draw batches into A's own draw context; no
 *    epochs, no constants, no seen[]) and into the word log (MB records; whole FIFO packets as one entry,
 *    rsx_live_draw_p1_packet from cellGcmSys.c's batch path). At each END it captures the draw: the skip predicate,
 *    its layout (own program memo), the fetch (fetch_batches_hoisted on A's context and register copy: indices, plan,
 *    GP_PULL's raw copy laid out as gp_upload would, or the float4 conversion when not pulled), the occurrence map /
 *    W2 raw indices and restart cuts, the fragment program's bytes (compared every draw, sent when changed), each
 *    enabled texture's content check on A's own write-watch tracker (bytes sent when its hash changed), vertex texture
 *    bytes always. One DRAW record holds it all plus the END word. Labels, reports, flips, blits and the report hold
 *    stay where they are in cellGcmSys.c.
 *  The recorder replays the log in order through rsx_live_draw_method (the serial dispatch and sinks, unchanged), and
 *    at the DRAW record's END sink_end_impl takes the fetch from the record (p1_r_fetch), guest_ptr answers from the
 *    record (p1_r_guest_ptr), texture_srv_slot uses A's hashes, gp_upload copies A's image, gp_fallback converts A's
 *    raw copy. No guest re-reads, no gp_upload of guest bytes, no ld_dirty_sync on the recorder.
 *
 * Records go to the recorder in chunks: A publishes every P1_CHUNK draws (400) or P1_CHUNK_KB (1024) of log, and at
 * every sync point (labels / reports / flips / pass ends: rsx_live_draw_vtx_join), present, drain and wait.
 *
 * p1fix (2026-12-05, ascension host/fps240/p1/p1fix.diff) changes three things above:
 *  - Draws that are not pulled: A keeps no float4 vertices. The fetch on A stops before the conversion
 *    (dc.wk_vdefer = 2, fetch_batches_hoisted) and A copies each attribute's raw span (stable_first..stable_last,
 *    overlapping spans merged) plus the fetch plan's attributes and the references (one run: the first only) into the
 *    record (P1_D_RAW). The recorder rebuilds the plan over those bytes (p1_r_raw_plan) and converts as the serial
 *    walker does: W_VDIRECT's direct form when it would take it, else into the staging copy. Only draws with an
 *    attribute that has no contiguous span are still converted on A (counted: "A converted").
 *  - INLINE_ARRAY draws: A keeps the stream in its own register copy (inline_data, as the dispatch does), runs the
 *    fetch over it and captures it like any other raw draw (P1_D_INL too). No live fetch, no drain.
 *  - Chunks: labels / semaphores / reports no longer publish (the guest sees only what A wrote; every guest read a
 *    draw needs is in its record before A passes the next release). A publishes at P1_CHUNK draws, at P1_CHUNK_KB of
 *    log (record heads, words, captures; the bulk payload -- vertex bytes, pulled images, indices, texture bytes -- does
 *    not count), at flips / presents, at the end of each walker pass (rsx_live_draw_p1_kick: A may park next), and
 *    before any wait (drain, ring full, frame depth). Blits / resolves no longer publish by themselves.
 *  - The ring's A-side, shared and recorder-side fields sit on their own cache lines; A refreshes the recorder's
 *    position only when its cached copy says the ring is full; per-word counters are batched; the split timers run on
 *    one draw / packet in P1_SPLIT (8), scaled.
 * Test switches for these (unset = the p1fix behaviour): P1_RAW=0 (A converts float4, as p1s2), P1_INL_LIVE=1
 * (inline draws live + drain, as p1s2), P1_PUB_SYNC=1 (publish at every label again), P1_SPLIT=<n> (1: every draw,
 * 0: no split timers).
 *
 * Where A waits (all counted on the [p1] line): ring full; frame depth at a flip (P1_DEPTH, default 1); a draw it
 * cannot capture (SYNC: inline/immediate stream, record too big, texture bigger than 32 MB) -- A drains, the recorder
 * fetches that draw live; rsx_live_draw_flush (FLUSH + drain); a 1:1 blit into VRAM with LD_BLIT_GUEST_SKIP=1
 * (P1_BLIT=1, default: A drains and uses the recorder's real answer, exact; P1_BLIT=0: "not copied", A also does the
 * guest copy, counted as kept); P1_VERIFY (every draw).
 *
 * Switches (all off by default; unset P1 = today's code exactly):
 *   P1=1            the pipeline, from the 60th presented frame on (P1_K must be unset or 1).
 *   P1_AB=1         on and off in turns, one [draws] window each ("[draws] per 5s: p1 window ON|OFF"), at flips.
 *   P1_VERIFY=1     test: A drains after every draw; the recorder fetches every draw again from guest memory and
 *                   compares (counts, layout, float4 vertices, GP raw groups + root constants, occurrence map, cuts),
 *                   compares the program and texture bytes with guest memory and A's register copy (regs[] + vp[]
 *                   hash) with its own at every END ([p1v] line). Slow.
 *   P1_DEPTH=<n>    frames the recorder may be behind A (default 1).
 *   P1_CHUNK=<n> / P1_CHUNK_KB=<k>  publish granularity (400 draws / 1024 KB).
 *   P1_RING_MB=<n>  hand-off ring (256 since p1fix: ~55 MB a frame on the rooftop; a power of two, 16..1024).
 *   P1_SPIN_US=<n>  the recorder's spin before it sleeps (5).
 *   P1_BLIT=0       see above.
 *   P1_PIN=0        leave the recorder's affinity alone (default: every processor of the process but A's core and
 *                   its SMT sibling); P1_PIN_LP=<n>: the recorder on logical processor n only.
 *   P1_PRIO_R=1/2   the recorder above normal / highest.
 * Forced with P1=1 (also when P1 then refuses): OCCL off (0xFFFF answers), LD_EQ_CHECK off.
 * Refused (P1 stays off, one line says why): see p1_init.
 *
 * p1k2 (2026-12-05, step 3 of DESIGN.md section 6; ascension host/fps240/p1/p1k2.diff). Each sub-step has its own
 * switch, all off by default (unset: the step-2 / p1fix code above, unchanged):
 *   P1_TLS=1   3a: the "TL" globals (rsx_dispatch.c's epochs, g_ld_rec, s_vlm, s_pso_same, s_psc, s_reuse, s_rv) are
 *              reached through a thread-local pointer (rsx_p1_decl.inc P1_TL_DEF); each recorder thread points at its
 *              own copy. The values follow the translation by copy: main -> recorder at P1 start, recorder ->
 *              recorder where a chunk moves to the other recorder (K=2), recorder -> main at P1 stop. Exact by
 *              construction (only the thread holding the translation reads or writes them). Unset: one copy, as before.
 *   P1_DIR=1   3b: A decides each draw's colour-target key (current_surface's surface_get key: location, offset, key
 *              pitch, clip w/h, format) from its register copy and puts it in the DRAW record; the recorder's
 *              current_surface takes it. The texture directory's order-dependent input (the content version: write
 *              watch + hash) is A's since step 2. P1_DIR_VERIFY=1 (implies P1_DIR): the recorder also derives the
 *              key from its own registers and compares ([p1k] "dir checks / mismatches", must be 0). The slot choice
 *              (surface_get / texture LRU / resources) stays on the recorder, in chunk order (see the baton below).
 *   P1_CL=1    3c: chunks. A cuts the log into chunks (P1_CHUNK draws / P1_CHUNK_KB of log, a flip; never inside
 *              BEGIN/END) and writes a register snapshot (regs[] + vp[], P1_OP_SNAP) at each chunk's start (P1_SNAP=0:
 *              none); the recorder submits its command list at each chunk end (an early submit: Close,
 *              ExecuteCommandLists, Signal, the next allocator of the present pair; as OCCL=2's ld_flush_async) and
 *              checks the snapshot against its own registers ([p1k] "snapshot checks / mismatches", must be 0).
 *              Passes / waits still publish (latency) without cutting.
 *   P1_K=2     3d: two recorders; chunk n goes to recorder n % K (round robin), the lists go to the queue in chunk
 *              order. Forces P1_CL=1. FALLBACK (counted, [p1k] "chunks under the baton"): the translation of a chunk
 *              (dispatch replay, sinks, surfaces, textures, pipelines, descriptors, rings, the D3D12 list) is still
 *              done on shared state, so a chunk is translated only once the previous one is done and submitted (the
 *              "baton", in chunk order). That keeps K=2 exact; what runs in parallel is only the waiting / ring
 *              reading. Per-recorder ring parts, descriptor ranges and lists are therefore not split yet; the
 *              pipeline queue's single producer moves to the baton holder (counted). The snapshot check at each
 *              chunk start is the "recorder's registers at the end of chunk n-1 == A's snapshot for chunk n" check.
 *   P1_PIN=1 (default) with K=2: the recorders go on physical cores of their own: not A's core, not a core any
 *              pinned thread of the process (SPU lanes, PPU, kernel, helpers: thread CPU sets or a 1-2 LP affinity)
 *              uses, not each other's; A's L3 first. P1_PIN=2: that plan with K=1 too. P1_PIN_LPS=a,b: recorder r on
 *              LP a / b. K=1 without P1_PIN=2: step 2's "every processor but A's core".
 *   Counters: [p1k] per 5 s (per recorder busy / idle / baton-wait ms, chunks; ECLs per frame, submit lag, skipped
 *   submits by reason; A's snapshot ms per frame, cuts by reason, cuts deferred inside BEGIN/END, chunk-table waits).
 *
 * gpdirect (2026-12-05; ascension host/fps240/p1/gpdirect.diff). P1_GPDIRECT=1 (default off; unset: the code above,
 * unchanged): a pulled (GP_PULL) draw's upload image is written by A straight into a persistently mapped UPLOAD-heap
 * buffer ring of P1's own (s_p1_gpd, P1_GPD_MB, default 256, a power of two 16..1024), not into s_p1_ring; the DRAW
 * record carries its offset (gpd_off) and its end position (gpd_end) with P1_D_GPD, and the recorder binds that VA
 * (dc.p1_gpd_va: root SRV t20, the same image bytes at the same relative layout, 64-aligned base, the root constants
 * from the record as before): no memcpy in gp_upload, no vertex-ring bytes. A writes the image sequentially (memcpy /
 * memset, no read-back: write-combined memory). Lifetime: the recorder stores the end position of each GPD draw it
 * has finished (r_done); every Signal(v) on the queue after recorded work (ld_flush, P1_CL's chunk submit, OCCL's early
 * submit) pushes (v, r_done) into a small locked queue (p1_gpd_signaled; full: the newest entry is raised, which is
 * later, so safe). A frees space only up to the position of the newest entry whose fence GetCompletedValue has
 * passed (p1_gpd_poll, only when its cached free space is short). An image never straddles the ring's end. Ring full:
 * A publishes, then waits on the oldest pending fence (SetEventOnCompletion, counted + timed) for at most
 * P1_GPD_WAIT_MS (default 16); still full: today's path (the image into s_p1_ring), and no more waits until an
 * allocation succeeds again. Fallbacks (today's path, counted): too big (> ring / 4), ring full, no ring (creation
 * failed). With P1_VERIFY the image also goes into the record (P1_D_GPCPU) for the existing checks, and the recorder
 * compares the GPU-ring copy with it. A pulled draw whose pipeline is not built yet converts from the record's copy, or
 * from the GPU ring when there is none (an uncached read; counted). P1_K=2: refused (one line). P1_CL=1 with K=1 works.
 * Counters: [p1gpd] per 5 s.
 *
 * gpcopy (2026-12-05; ascension host/fps240/p1/gpcopy.diff). Both default off; unset: the gpdirect code above, unchanged.
 *   P1_GPCOPY=<n> (1..8; needs P1_GPDIRECT=1): A does not copy a pulled image into the GPU ring itself. Right after the
 *     draw's fetch (before its texture / program captures, so the copies overlap the rest of A's capture) A takes the
 *     ring room as gpdirect does and posts copy jobs (guest span -> ring offset, the 32 zero bytes after each group with
 *     the group's last piece: the same bytes p1_a_gp_image writes) to a lock-free job ring served by n worker threads
 *     (spin P1_GPC_SPIN_US, default 20, then sleep on their own event). A group over P1_GPC_SPLIT_KB (default 32) is cut
 *     at 64-byte ring addresses into pieces any worker may take; a group under P1_GPC_MIN bytes (default 256) and the
 *     float4 constants (A's own draw context, rewritten by the next draw) are written by A at once.
 *     EXACTNESS 1 (source stability): before every step that lets the PPU / an SPU reuse guest memory, A waits until
 *     every posted job is done (the copy fence: posted == done; A takes and runs pending jobs itself meanwhile, so the
 *     wait is at most the longest job in flight). The steps (cellGcmSys.c gcm_rsx_process_fifo_unlocked tags each,
 *     GCM_GPC_FENCE): NV406E semaphore words, the reference (0x50), the back-end / texture-read label releases
 *     (0x1D70 / 0x1D74), every GET_REPORT (ZPASS too), 2D / inline transfers, flip words (FEAD / E920), user commands,
 *     and the pass end (before GET and the references are published, the park, the vblank / flip / event handlers that
 *     run between passes, a ring recycle). Back-stops here: p1_a_sync_point (any other vtx_join), the pass kick, drain,
 *     flush, stop. Write watch / texture versions: the jobs only read guest memory.
 *     EXACTNESS 2 (GPU visibility): each DRAW record carries its last job's ticket (gpc_end); the recorder waits for
 *     every job before it (p1_gpc_r_wait: a contiguous done mark, it runs pending jobs too) in p1_r_fetch, i.e. before
 *     the draw is recorded, before its VA is bound, before any submit, before the P1_VERIFY ring compare and before a
 *     pulled fallback reads the ring.
 *   P1_GPC_PIN=0: leave the workers' affinity alone (default: one free physical core each -- not A's, not the
 *     recorders', not a pinned thread's -- A's L3 first; too few: any LP but A's core). P1_GPC_PRIO=1: above normal.
 *   P1_GPNT=1 (needs P1_GPDIRECT=1; with or without P1_GPCOPY): whoever writes an image into the GPU ring (A or a
 *     worker) uses non-temporal 32-byte stores, the source prefetched 768 bytes ahead, the 32 zero bytes after a group
 *     in the same stream (each group's bytes rounded up to 16 with zeros: the gap before the next 16-aligned group,
 *     which the image leaves undefined, gets zeros), one sfence before the records are published (A) / per job
 *     (worker). Instead of memcpy + memset (regular stores into write-combined memory, partial lines at each group end).
 *   Counters: [p1gpc] per 5 s.
 *
 * ACUT S1 (2026-12-05; ascension host/fps240/p1/ACUT.md sections 4 / 7, acut-s1.diff). Single-thread exact cuts on A,
 * each default off (unset: the code above, unchanged). The walker's own (ACUT_PK2 / ACUT_SMALLPK / ACUT_SYNC, S0's
 * ACUT_COUNT) are in cellGcmSys.c ([acut] line). Here:
 *   P1_IBDIRECT=1 (C1; needs P1_GPDIRECT=1): on A, w2_idx_collect's one index pass (byte swap + min / max) writes the
 *     draw's 16-bit indices straight into gpdirect's GPU-visible ring (the same allocator and fence retire; p1_a_ibd_take
 *     before the pass, p1_a_ibd_keep after it succeeded). The DRAW record carries P1_D_IBD + ibd_off / ibd_end instead
 *     of the indices; the recorder binds that VA (dc.p1_ibd_va) for the W2 form in sink_end_impl / ld_draw_reuse_try
 *     instead of gg2_icopy into its index ring (and takes no index-ring bytes). The bytes are the pass's output, the
 *     ones today's record and gg2_icopy carry. r_done = the later of the image's / the indices' end.
 *     P1_IBD_VERIFY=1 (also with P1_VERIFY): A also makes today's staging copy (a second pass from guest memory) and
 *     the record carries it as today; the recorder compares the ring's bytes with it ([acut-p1] "ring vs record").
 *   ACUT_TEXMEMO=1 (C2): a per-unit memo of p1_a_tex (p1_a_tex_memo_hit: the conditions). ACUT_TEXMEMO_VERIFY=1: every
 *     hit runs the full way too and compares (cap, send decision, texture); the full answer is used.
 *   Counters: [acut-p1] per 5 s.
 */

#include <tlhelp32.h>   /* p1k2: the pin plan's thread list */

typedef struct { u32 op, size; u64 seq; } p1_hdr;   /* 16 bytes; size includes it, a 16-byte multiple */

#define P1_MB_MAX   1024u                          /* pairs in one MB record */
#define P1_MB_HEAD  32u
#define P1_MB_BYTES (P1_MB_HEAD + P1_MB_MAX * 8u)
#define P1_PK_MAX   1000u                          /* longest packet logged as one entry */
typedef struct { p1_hdr h; u32 n, pad[3]; } p1_mb;  /* then n pairs: {method, arg} or a packet entry */

enum { P1_CAP_TEX = 1u, P1_CAP_VTEX = 2u, P1_CAP_READABLE = 4u, P1_CAP_DATA = 8u };
typedef struct { u32 loc, off, span, flags; u64 hash; u32 o_data, pad; } p1_cap;   /* 32 bytes */

enum { P1_D_CAPTURED = 1u,   /* A looked at it (else: no packets / movie: nothing drawn) */
       P1_D_LIVE = 2u,       /* the recorder fetches it from guest memory (A waits: SYNC) */
       P1_D_SYNC = 4u,       /* A waits for the recorder to finish this draw */
       P1_D_VERTS = 8u,      /* float4 vertices at o_verts (vbytes) */
       P1_D_GP = 16u,        /* GP_PULL: the upload image at o_verts (p1_gp.total bytes), the p1_gp block at o_gp */
       P1_D_W2IDX = 32u,     /* W2_IDX: o_occ holds the raw 16-bit indices, w2_lo */
       P1_D_RAW = 64u,       /* p1fix: raw spans at o_verts (vbytes), the p1_rv block at o_rv; the recorder converts */
       P1_D_INL = 128u,      /* p1fix: an INLINE_ARRAY draw (its stream is the raw span) */
       P1_D_GPD = 256u,      /* gpdirect: P1_D_GP's image is in the GPU ring at gpd_off (ends at position gpd_end) */
       P1_D_GPCPU = 512u,    /* gpdirect + P1_VERIFY: a copy of it at o_verts too */
       P1_D_IBD = 1024u };   /* ACUT P1_IBDIRECT: P1_D_W2IDX's indices are in the GPU ring at ibd_off (ends at ibd_end);
                              * o_occ holds them too only with P1_IBD_VERIFY / P1_VERIFY */
enum { P1_FP_NONE = 0, P1_FP_OK, P1_FP_NULL };
enum { P1_LIVE_INLINE = 1, P1_LIVE_BIG, P1_LIVE_IDX, P1_LIVE_TEX, P1_LIVE_REC };
typedef struct {
    p1_hdr h;
    u32 method, arg, flags, why;
    u32 fetch_ok, n_verts, n_refs, n_source_refs, refs_remapped, n_cuts, vbytes;
    u32 fp_kind, fp_loc, fp_off, fp_size, fp_slot, fp_new;
    u32 n_caps;
    u32 o_verts, o_occ, o_cuts, o_fp, o_caps, o_gp;
    u32 w2_lo, ibd_off;              /* ACUT P1_IBDIRECT: ibd_off = P1_D_IBD's offset in the GPU ring (was pad) */
    u32 o_rv, gpd_off;              /* p1fix: P1_D_RAW's p1_rv block; gpdirect: P1_D_GPD's offset in the GPU ring */
    u64 gpd_end;                     /* gpdirect: the ring position after that image (the recorder's r_done) */
    u64 gpc_end;                     /* gpcopy: every copy job before this ticket must be done (0: none posted) */
    u64 ibd_end;                     /* ACUT P1_IBDIRECT: the ring position after those indices (the recorder's r_done) */
    u32 dir[6], dir_on, pad3;        /* p1k2 P1_DIR: colour target 0's surface_get key as A decided it */
    u64 rhash;                       /* P1_VERIFY: A's regs[] + vp[] before the END word */
    rsx_vertex_layout_plan layout;   /* (P1_D_GP: the pulled layout, raw = 2) */
} p1_draw;
typedef struct {
    u32 c[36];
    u32 nc, total, base_offset, divider_mask;
    rsx_vertex_ref ref0;
    u32 n_attr, n_grp, n_const, const_at;
    u32 grp_dst[RSX_DSP_NUM_VERTEX_ATTR + 1], grp_bytes[RSX_DSP_NUM_VERTEX_ATTR + 1];
} p1_gp;   /* then n_attr rsx_vertex_fetch_attr (one per layout slot) */
/* p1fix: a draw that is not pulled, as A's fetch planned it, before the conversion. The attributes are the plan's
 * (stable_base replaced by span_off into the raw bytes at the draw's o_verts); refs: one run (ref0 + i) or n_refs
 * references at o_refs (offsets from the draw record). */
typedef struct {
    u32 n_attr, run, inl, inline_bytes;
    rsx_vertex_ref ref0;
    u32 base_offset, divider_mask, o_refs, n_seg;
    u32 span_off[RSX_DSP_NUM_VERTEX_ATTR];   /* per layout slot: byte offset from o_verts, ~0: no span */
} p1_rv;   /* then n_attr rsx_vertex_fetch_attr */
#define P1_DRAW_HEAD ((u32)((sizeof(p1_draw) + 15u) & ~(size_t)15u))
#define P1_GP_HEAD   ((u32)((sizeof(p1_gp) + 15u) & ~(size_t)15u))
#define P1_RV_HEAD   ((u32)((sizeof(p1_rv) + 15u) & ~(size_t)15u))
#define P1_TEX_MAX   (32u << 20)
#define P1_A16(x)    (((x) + 15u) & ~15u)

static struct {
    int verify, depth, spin_us, ring_mb, chunk, chunk_kb, blit, pin, pin_lp, prio_r, ab, blit_skip;
    int raw, inl_live, pub_sync, split;   /* p1fix: P1_RAW, P1_INL_LIVE, P1_PUB_SYNC, P1_SPLIT */
    int k, cl, ck, tls, dir, dir_verify, snap;   /* p1k2: P1_K, P1_CL, chunk mode (cl or K > 1), P1_TLS, P1_DIR(_VERIFY), P1_SNAP */
    int pin_lps[P1_KMAX];                 /* p1k2: P1_PIN_LPS (-1: none) */
    KAFFINITY r_mask[P1_KMAX];            /* p1k2: each recorder's affinity (0: leave it) */
    volatile int want;
    LONGLONG qpf;          /* TSC ticks per second */
    LONGLONG qpc_f;        /* QPC ticks per second */
    KAFFINITY a_core;      /* A's physical core (with its SMT sibling) */
} s_p1_cfg;

/* p1fix: each group on its own cache line (p1s2 had A's write position, the recorder's read / release positions and
 * the flags in one or two lines: every record moved them between the two cores). */
#define P1_LINE __declspec(align(64))
static struct {
    P1_LINE u8* buf; u64 cap, mask;           /* read-only while running */
    HANDLE r_ev, a_ev, r_thread;
    DWORD r_tid;
    P1_LINE u64 w, seq;                       /* A: write position (bytes since the start), record count */
    u64 pub_w; u32 pub_draws;                 /* A: at the last publish */
    u64 pub_bulk;                             /* A: bulk payload bytes since the last publish (not log: P1_CHUNK_KB) */
    u64 rel_seen;                             /* A: the recorder's release position as A last read it */
    P1_LINE volatile u64 pub;                 /* A -> R: records before this are complete */
    volatile u64 lag_pos; volatile LONGLONG lag_t0;   /* one chunk's publish -> done, sampled */
    P1_LINE u64 rd;                           /* R: read position */
    P1_LINE volatile u64 rel;                 /* R -> A: records before this are done with */
    P1_LINE volatile LONG r_sleep;            /* R sleeps (A wakes it at a publish) */
    P1_LINE volatile LONG a_wait;             /* A waits (R wakes it after a record) */
    P1_LINE volatile LONG presents_a;         /* flips A handed over */
    P1_LINE volatile LONG presents_r;         /* flips the recorder has done */
} s_p1_ring;

/* p1k2: the recorders (chunk mode: P1_CL=1 or P1_K=2; the step-2 loop keeps s_p1_ring's r_*), and the chunk table. A
 * chunk is the log from one cut to the next; chunk n is recorder n % K's. The baton is the next chunk to translate:
 * every chunk before it is translated and submitted (the K=2 fallback: the translation is serial, in chunk order). */
enum { P1R_IDLE_Q, P1R_BATON_Q, P1R_SLEEPS, P1R_WAKES, P1R_CHUNKS, P1R_N };
typedef struct {
    HANDLE thread, ev; DWORD tid; int id;
    P1_LINE volatile LONG sleep;              /* R sleeps (A / the other recorder wakes it) */
    P1_LINE volatile long long n[P1R_N];      /* its own counters (QPC ticks for the _Q ones) */
} p1_rec_t;
static p1_rec_t s_p1_rec[P1_KMAX];
typedef struct { u64 start, end; LONGLONG t_cut; volatile LONG closed; int why; } p1_ck_t;
#define P1_CK_N 1024u
static p1_ck_t s_p1_ck[P1_CK_N];
static struct {
    P1_LINE volatile u64 head;                /* A: chunks opened (the open one is head - 1 while `open`) */
    P1_LINE volatile u64 baton;               /* R: the next chunk to translate */
    P1_LINE int open;                         /* A: a chunk is open */
    u64 w0, w_snap;                           /* A: the open chunk's start; the position after its snapshot */
    u64 draws, bulk;                          /* A: draws / bulk bytes of the open chunk published so far */
    int holder;                               /* P1_TLS: whose TL copies hold the translation's values (-1: main) */
} s_p1_cks = { 0 };
static void p1_r_wake(int r)
{
    p1_rec_t* me = &s_p1_rec[r];
    if (me->ev && __atomic_load_n(&me->sleep, __ATOMIC_SEQ_CST) && InterlockedExchange(&me->sleep, 0)) {
        SetEvent(me->ev);
        me->n[P1R_WAKES]++;
    }
}
static void p1_r_wake_all(void) { for (int r = 0; r < s_p1_cfg.k; r++) p1_r_wake(r); }

static rsx_dispatch s_p1_rsx;   /* A's raw register copy (regs[], vp[], BEGIN/END state; nothing else is kept) */
static struct {
    draw_ctx a_dc;               /* A's draw context */
    u8* mb; u32 mb_n;            /* the open method batch */
    u32 mb_pk_pairs;             /* p1fix: pairs of the open batch that are packet entries (the rest: single words) */
    u32 pk_n, dr_n;              /* p1fix: packets / draws seen (P1_SPLIT sampling) */
    u32 frame;                   /* A's frame count (the texture checks' "once a frame") */
    int live;                    /* this BEGIN/END needs the live fetch (inline stream, P1_INL_LIVE=1) */
    DWORD tid;
} s_p1_wa;

typedef struct { u32 loc, off, size, valid; u8* bytes; u32 cap; } p1_fp_slot;
#define P1_FP_SLOTS 1024u
static p1_fp_slot s_p1_afp[P1_FP_SLOTS], s_p1_rfp[P1_FP_SLOTS];   /* A's copies; the recorder's mirror */
static u32 p1_fp_slot_of(u32 loc, u32 off) { return ((((off >> 4) * 0x9E3779B1u) ^ (loc * 0x85EBCA6Bu)) >> 22) & (P1_FP_SLOTS - 1u); }

/* A's texture content tracker per (location, offset, span), open addressing; cleared when 3/4 full. */
typedef struct {
    u32 loc, off, span, used;
    u64 hash, sent;
    u32 dirty_gen, hashed_frame, dynamic_frame, io_gen;
    u8 readable, sent_valid;
} p1_tct_t;
#define P1_TCT_N 16384u
static p1_tct_t* s_p1_tct;
static u32 s_p1_tct_n;
static u32 s_p1_tct_gen;   /* ACUT_TEXMEMO: bumped whenever the tracker is cleared */
static u32 p1_tct_index(u32 loc, u32 off, u32 span)
{
    u32 h = (off >> 6) * 0x9E3779B1u ^ span * 0x85EBCA6Bu ^ loc * 0xC2B2AE35u;
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
    return h & (P1_TCT_N - 1u);
}
static p1_tct_t* p1_tct_get(u32 loc, u32 off, u32 span)
{
    if (s_p1_tct_n >= P1_TCT_N / 4u * 3u) { memset(s_p1_tct, 0, P1_TCT_N * sizeof(p1_tct_t)); s_p1_tct_n = 0; s_p1_tct_gen++; }
    for (u32 i = p1_tct_index(loc, off, span);; i = (i + 1u) & (P1_TCT_N - 1u)) {
        p1_tct_t* e = &s_p1_tct[i];
        if (!e->used) { s_p1_tct_n++; return e; }
        if (e->loc == loc && e->off == off && e->span == span) return e;
    }
}
static p1_tct_t* p1_tct_find(u32 loc, u32 off, u32 span)
{
    for (u32 i = p1_tct_index(loc, off, span);; i = (i + 1u) & (P1_TCT_N - 1u)) {
        p1_tct_t* e = &s_p1_tct[i];
        if (!e->used) return NULL;
        if (e->loc == loc && e->off == off && e->span == span) return e;
    }
}

/* A's vertex-program input masks (ld_current_vertex_layout's answer from A's vp[], its own memo). */
#define P1_VPM_N 1024u
typedef struct { u32 start, instrs, ok, cap; u8* bytes; rsx_vertex_layout_plan plan; int vel; } p1_vpm_t;
static p1_vpm_t s_p1_vpm[P1_VPM_N];

static struct {
    const p1_draw* cur;          /* the DRAW being translated */
    u32 used_caps;               /* bit i: cap i's bytes were read for this draw */
    int resolve_ok, blit_result;
    int late_on, late_hit; u64 late_hash; rsx_dsp_texture late_t;
    u8* fp_scratch;              /* a program read past its size (0xFF after it) */
    u8* tmp; u64 tmp_cap;        /* P1_VERIFY: a raw draw converted from its record (p1fix) */
    rsx_vertex_ref* vrefs; u32 vrefs_cap;   /* P1_VERIFY: a raw draw's run of references (p1fix) */
    rsx_vertex_fetch_plan vplan; /* P1_VERIFY: the plan over a raw draw's record (p1fix) */
} s_p1_rc;

/* The recorder's copies of texture bytes a record carried but no decode read. */
typedef struct { u32 loc, off, span, used; u64 hash; u8* bytes; u32 cap; } p1_kept_t;
#define P1_KEPT_N 4096u
static p1_kept_t* s_p1_kept;

/* p1fix: A's counters first, the recorder's from a cache line of their own (s_p1_n is line-aligned). */
enum { P1S_WORDS, P1S_PK, P1S_PK_WORDS, P1S_RECORDS, P1S_BYTES, P1S_DRAWS, P1S_CAPTURED, P1S_LIVE, P1S_SYNC,
       P1S_VBYTES, P1S_GP, P1S_GPBYTES, P1S_FP_SENT, P1S_FP_BYTES, P1S_TEX_SENT, P1S_TEX_BYTES, P1S_VTEX_BYTES, P1S_W2IDX,
       P1S_T_FETCH, P1S_T_COPY, P1S_T_TEX, P1S_T_FP, P1S_T_REC, P1S_T_CAP, P1S_T_PK, P1S_T_PUB, P1S_PUBS, P1S_PUB_DRAWS,
       P1S_W_RING_T, P1S_W_RING_N, P1S_W_DEPTH_T, P1S_W_DEPTH_N, P1S_W_DRAIN_T, P1S_W_DRAIN_N, P1S_A_PUMPS,
       P1S_BLITS, P1S_BLIT_DRAIN, P1S_BLIT_KEPT, P1S_FLUSHES, P1S_FLIPS, P1S_WAKES, P1S_STARTS, P1S_STOPS,
       P1S_LIVE_WHY,
       /* p1fix (A): raw draws / bytes / reference bytes, inline draws / bytes, draws A still converted, runs; publishes
        * by reason; labels that no longer publish; refreshes of the recorder's position; the T_RAW timer */
       P1S_RAW = P1S_LIVE_WHY + 8, P1S_RAWBYTES, P1S_REFBYTES, P1S_RAWRUN, P1S_INL, P1S_INLBYTES, P1S_CONV, P1S_SEGS,
       P1S_PUB_WHY, P1S_SYNCPTS = P1S_PUB_WHY + 8, P1S_REL_READS, P1S_T_RAW, P1S_PUB_BULK,
       /* p1k2 (A): chunks opened, cut by reason (P1_PUB_*), cuts deferred inside BEGIN/END, empty chunks kept open,
        * snapshots and their time, waits for chunk-table room, the stop's wait for every chunk, P1_DIR keys sent */
       P1S_CK_OPEN, P1S_CK_CUT, P1S_CK_DEFER = P1S_CK_CUT + 8, P1S_CK_EMPTY, P1S_SNAPS, P1S_T_SNAP, P1S_W_CK_T, P1S_W_CK_N,
       P1S_W_STOP_T, P1S_W_STOP_N, P1S_DIR_SENT, P1S_A_END,
       /* the recorder's */
       P1S_R_IDLE_Q = (P1S_A_END + 7) & ~7, P1S_R_SLEEPS, P1S_LAG_T, P1S_LAG_N,
       P1S_MISS, P1S_OUTSIDE, P1S_PROBE, P1S_LATE, P1S_STALE, P1S_KEPT, P1S_NOTCAP, P1S_GP_FB, P1S_TEXN, P1S_MOVIE_WORDS,
       P1S_PKFB, P1S_R_RAW, P1S_R_DIRECT, P1S_R_STAGED,
       P1S_V_DRAWS, P1S_V_REGN, P1S_V_REGS, P1S_V_COUNTS, P1S_V_LAYOUT, P1S_V_VERTS, P1S_V_GPN, P1S_V_GPRAW,
       P1S_V_OCC, P1S_V_CUTS, P1S_V_FP, P1S_V_TEXB, P1S_V_TEXLIVE,
       P1S_V_RAWN, P1S_V_RAW, P1S_V_RAWREFS, P1S_V_RAWCONV, P1S_V_INLN,
       /* p1k2 (the recorder holding the translation): snapshot checks / mismatches, P1_DIR keys used / checked /
        * mismatched, chunk submits (ExecuteCommandLists) and their lag from A's cut, skipped submits by reason
        * (P1_SUB_*), TL hand-offs, pipeline-queue producer moves */
       P1S_V_SNAPN, P1S_V_SNAP, P1S_DIR_USED, P1S_V_DIRN, P1S_V_DIR, P1S_ECL, P1S_ECL_LAG_T, P1S_SUB_SKIP,
       P1S_TL_HAND = P1S_SUB_SKIP + 8, P1S_PROD_HAND, P1S_N };
/* p1k2: why a chunk's submit was skipped (P1S_SUB_SKIP + n) */
enum { P1_SUB_FLIP = 0, P1_SUB_STOP, P1_SUB_NOTREADY, P1_SUB_NOASYNC, P1_SUB_FD, P1_SUB_MOVIE, P1_SUB_ALLOC, P1_SUB_HOST };
/* why A published (P1S_PUB_WHY + n) */
enum { P1_PUB_DRAWS = 0, P1_PUB_KB, P1_PUB_FLIP, P1_PUB_PASS, P1_PUB_WAIT, P1_PUB_SYNC, P1_PUB_STOP, P1_PUB_OTHER };
static P1_LINE volatile long long s_p1_n[P1S_N];

/* gpdirect (P1_GPDIRECT=1): the GPU-visible ring A writes pulled images into, its retire queue, its counters. */
enum { P1G_DIRECT, P1G_BYTES, P1G_FB_OFF, P1G_FB_BIG, P1G_FB_FULL, P1G_FB_EMPTY, P1G_W_T, P1G_W_N, P1G_POLLS,
       P1G_SIGNALS, P1G_COALESCE, P1G_R_RINGREAD, P1G_V_N, P1G_V_BAD, P1G_N };
#define P1_GPD_QN    256u   /* pending (fence, position) pairs */
#define P1_GPD_ALIGN 64u    /* each image's start (the pulled shader needs 16, as the vertex ring gave it) */
#define P1_GPD_SLACK 4096u  /* bytes past the ring's end in the buffer (a load never leaves the resource) */
static struct {
    int req, mb, wait_ms, tried;              /* P1_GPDIRECT, P1_GPD_MB, P1_GPD_WAIT_MS; creation tried */
    ID3D12Resource* res; u8* map; D3D12_GPU_VIRTUAL_ADDRESS va;
    u64 cap, mask;
    HANDLE ev;                                /* A: its fence wait */
    P1_LINE u64 w;                            /* A: allocation position (bytes since the start, 64-aligned) */
    u64 retired;                              /* A: every position before this is free (its fence passed) */
    int starved;                              /* A: the last full ring timed out: no wait until an allocation succeeds */
    volatile long long hw;                    /* A: high-water of the bytes in flight (the stats line takes it) */
    P1_LINE volatile u64 r_done;              /* R: the end position of the last GPD draw the recorder finished */
    P1_LINE SRWLOCK lk;                       /* the queue: */
    u64 pushed;                               /*   r_done at the last push */
    u32 qh, qn;
    struct { u64 fence, pos; } q[P1_GPD_QN];
} s_p1_gpd;
static P1_LINE volatile long long s_p1_gn[P1G_N];

/* ACUT S1 (2026-12-05): P1_IBDIRECT (C1) and ACUT_TEXMEMO (C2) state, their counters ([acut-p1] line). */
/* (review: A's counters in lines 0-1, the recorder's from index 16 on their own line -- no per-draw line ping-pong) */
enum { P1I_TAKES, P1I_DRAWS, P1I_BYTES, P1I_FB_ALLOC, P1I_UNUSED,
       P1I_TM_HIT, P1I_TM_MISS, P1I_TM_V_N, P1I_TM_V_BAD,
       P1I_R_BOUND = 16, P1I_R_UNBOUND, P1I_V_N, P1I_V_BAD, P1I_N };
static P1_LINE struct {
    int ibd, ibd_verify;             /* P1_IBDIRECT; P1_IBD_VERIFY=1 (or P1_VERIFY): the record keeps today's copy, compared */
    P1_LINE u16* cur; u32 cur_off, cur_n; u64 cur_end; int cur_ok;   /* A: the current draw's indices in the GPU ring
                                                                      * (review: its own line; the recorder reads ibd_verify) */
    int tm, tm_verify, tm_refresh, tm_intra;   /* ACUT_TEXMEMO(_VERIFY); p1_a_tex's RSX_NO_TEX_REFRESH / LD_TEX_INTRAFRAME */
} s_p1_acut;
static P1_LINE volatile long long s_p1_in[P1I_N];
typedef struct { u32 regs[9], span, gen, valid; rsx_dsp_texture t; p1_tct_t* e; } p1_tmemo_t;
static p1_tmemo_t s_p1_tmemo[RSX_DSP_NUM_TEXTURES];
static int s_p1_pk_small;         /* ACUT_SMALLPK: the packet being logged is a small one (class 0) */
static p1_tct_t* s_p1_tct_last; /* ACUT_TEXMEMO: the entry p1_a_tex used last */

/* gpcopy (P1_GPCOPY=n) / P1_GPNT=1: the copy job ring, its workers, its counters. A job: dst <- src (len bytes), then
 * `zeros` zero bytes. done = ticket + 1 once finished (only ever rises: a slot is reused only after its job is done). */
#define P1_GPC_MAX 8
#define P1_GPC_QN  8192u
typedef struct { u8* dst; const u8* src; u32 len, zeros; volatile u64 done; u8 pad[32]; } p1_gpc_job;   /* 64 bytes */
/* A's fence reasons (cellGcmSys.c GCM_GPC_*: the first 8, the same numbers) */
enum { P1GC_SEM = 0, P1GC_REF, P1GC_LABEL, P1GC_REPORT, P1GC_2D, P1GC_FLIP, P1GC_USER, P1GC_PASS, P1GC_P1, P1GC_JOIN, P1GC_NWHY };
enum { P1C_IMG, P1C_JOBS, P1C_BYTES, P1C_A_SMALL, P1C_A_HELP, P1C_R_HELP, P1C_R_WAIT_T, P1C_R_WAIT_N, P1C_QFULL_T,
       P1C_QFULL_N, P1C_WAKES, P1C_NT_IMG, P1C_NT_BYTES, P1C_FREE,
       P1C_SYNC_T, P1C_SYNC_N = P1C_SYNC_T + P1GC_NWHY, P1C_N = P1C_SYNC_N + P1GC_NWHY };
volatile int g_p1_gpc_on;   /* cellGcmSys.c reads it: the fence calls are made only while it is set */
static struct {
    int n, spin_us, split, min, pin, prio, nt, started;   /* P1_GPCOPY, P1_GPC_SPIN_US / SPLIT_KB / MIN / PIN / PRIO, P1_GPNT */
    p1_gpc_job* q;
    HANDLE th[P1_GPC_MAX], ev[P1_GPC_MAX];
    KAFFINITY mask[P1_GPC_MAX];
    P1_LINE u64 a_posted;                     /* A: jobs written (published at each image's end) */
    u64 a_fenced;                             /* A: a_posted at the last fence that found everything done */
    int a_nt_dirty;                           /* A: non-temporal stores since the last publish (sfence first) */
    volatile long long max_out;               /* A: most jobs not done at a fence (the stats line takes it) */
    P1_LINE volatile u64 posted;              /* A -> takers: jobs before this are written */
    P1_LINE volatile u64 claim;               /* the next job to take (workers; A / the recorder when they wait) */
    P1_LINE volatile u64 done_n;              /* jobs finished */
    P1_LINE u64 r_wm;                         /* recorder: every job before this is done */
} s_p1_gpc;
typedef struct { P1_LINE volatile LONG sleep; volatile long long busy_t, jobs, bytes, sleeps; } p1_gpc_w;
static p1_gpc_w s_p1_gpw[P1_GPC_MAX];
static P1_LINE volatile long long s_p1_cn[P1C_N];
static void p1_gpc_fence(int why);

/* ACUT S3 (ACUT_W=<K>): the types the capture (p1_a_end's core) and the recorder share with rsx_acut.inc, which has the
 * code: A's DRAWREF record, the capture workers, the GPD / IBD sub-rings. Unset ACUT_W: s_acw.on stays 0, nothing of it
 * runs. ascension host/fps240/p1/ACUT-S3.md. */
#define ACUT_WMAX 4
enum { ACA_DRAWABLE = 1u, ACA_SYNC = 2u, ACA_RESTART = 4u };   /* p1_dref.aflags */
typedef struct { p1_cap cap; const u8* src; u32 send, pad; } p1_dcap;   /* 48 bytes: a capture, A's source, the send decision */
/* A's part of draw n: what p1_a_fp / the texture loops decided on A (A keeps the trackers). Then the program's bytes at
 * o_fp (fp_new), then n_caps p1_dcap at o_caps (offsets from the DRAWREF). */
typedef struct p1_dref {
    p1_hdr h;                        /* op P1_OP_DRAWREF; seq: the ring's (p1_commit) */
    u64 n;                           /* the draw seq (g_acut_draw_n after A's ++): the worker record's h.seq */
    u32 method, arg, aflags, why;    /* the END word; ACA_*; P1_LIVE_TEX with ACA_SYNC */
    u32 fp_kind, fp_loc, fp_off, fp_size, fp_slot, fp_new;
    u32 n_caps, o_fp, o_caps, dir_on;
    u32 dir[6];                      /* p1k2 P1_DIR: decided on A */
    u32 chk_arr, chk_idx, chk_pk, pad;   /* A's batches at the END (the worker compares its own: counted) */
    u64 rhash;                       /* ACUT_VERIFY: A's regs[] + vp[] before the END word */
    u64 t_walk;                      /* tsc at A's END */
} p1_dref;
#define P1_DREF_HEAD ((u32)((sizeof(p1_dref) + 15u) & ~(size_t)15u))
enum { P1_WR_RING = 0, P1_WR_W, P1_WR_V };   /* where a capture's record goes: the P1 ring (A), a worker's ring, verify */
struct p1_acw;
/* One capture's context: A's (s_p1_cx_a) or a worker's. */
typedef struct {
    rsx_dispatch* R;                 /* the register copy */
    volatile long long *n, *gn, *in; /* counters (A: s_p1_n / s_p1_gn / s_p1_in) */
    u32* dr_n;                       /* P1_SPLIT sampling */
    int* live;                       /* s_p1_wa.live (P1_INL_LIVE) */
    p1_vpm_t* vpm;                   /* the vertex-program memo (A: s_p1_vpm) */
    int wr;                          /* P1_WR_* */
    struct p1_acw* w;                /* P1_WR_W / P1_WR_V: the writer */
} p1_cx;
/* GPD / IBD sub-rings (ACUT_W): sub k < K worker k's, sub K A's own captures, sub K + 1 ACUT_VERIFY's CPU scratch. Each
 * is gpdirect's allocator and retire queue on its own part of the ring (base, a power-of-two cap). */
typedef struct {
    u64 base, cap, mask;
    HANDLE ev;                                /* the owner's fence wait */
    P1_LINE u64 w;                            /* owner: allocation position (bytes since its start) */
    u64 retired;                              /* owner */
    int starved;                              /* owner */
    volatile long long hw;                    /* owner: high-water */
    P1_LINE volatile u64 r_done;              /* recorder: end position of the last draw of this sub it finished */
    P1_LINE SRWLOCK lk;
    u64 pushed;
    u32 qh, qn;
    struct { u64 fence, pos; } q[P1_GPD_QN];
} p1_gsub;
#define P1_GSUB_N (ACUT_WMAX + 2)
static p1_gsub s_p1_gsub[P1_GSUB_N];
/* A's counters (ACA_*), the recorder's (ACR_*), a worker's (ACW_*). */
enum { ACA_DREFS, ACA_SELF_UNCAP, ACA_SELF_MOVIE, ACA_SELF_NOBEGIN, ACA_SELF_UNCERT, ACA_SELF_FATAL, ACA_N_RESTART,
       ACA_LEAD_N, ACA_LEAD_T, ACA_WANTPUB, ACA_WAKES, ACA_T, ACA_DREF_BYTES, ACA_BAR_N, ACA_BAR_T = ACA_BAR_N + 8,
       ACA_N = ACA_BAR_T + 8 };
enum { ACR_WAIT_N, ACR_WAIT_T, ACR_SYNC_WAKES, ACR_ROOM_WAKES, ACR_SEQ_BAD, ACR_MERGED,
       ACR_V_N, ACR_V_BAD, ACR_V_GAP, ACR_V_RING, ACR_V_SHAPE, ACR_V_MISS, ACR_N };
enum { ACW_DRAWS, ACW_PASSED, ACW_REPLAY_T, ACW_IDLE_T, ACW_ROOM_N, ACW_ROOM_T, ACW_SYNC_N, ACW_SYNC_T, ACW_SLEEPS,
       ACW_PRED_A, ACW_PRED_W, ACW_REGS_N, ACW_REGS_BAD, ACW_CHK_BAD, ACW_SEQ_BAD, ACW_POLLS, ACW_GPD_W_N, ACW_GPD_W_T,
       ACW_N };
typedef struct p1_acw {
    HANDLE th, ev; DWORD tid; int id, lp;
    p1_fx fx;                                 /* its fetch memos / scratch, its sub-ring, its counters */
    rsx_dispatch* rsx;                        /* its replayed register copy */
    draw_ctx* wdc;                            /* its draw context (not `dc`: rsx_live_draw.c's macro) */
    p1_vpm_t* vpm;                            /* its vertex-program memo (P1_VPM_N) */
    int live; u32 dr_n;
    p1_cx cx;
    u8* buf; u64 cap, mask;                   /* its record ring */
    P1_LINE u64 w, rel_seen, cur_n;           /* W: write position, the recorder's release as W last read it, the draw */
    u64 seen_n;                               /* W: END records replayed */
    u32 epoch;                                /* W: the start it runs for */
    P1_LINE volatile u64 pub, pub_n;          /* W -> recorder: records before pub are complete; pub_n the last draw */
    P1_LINE volatile u64 rel;                 /* recorder -> W: positions before rel are free */
    u64 rrd;                                  /* recorder: read position */
    P1_LINE volatile u64 next;                /* W -> all: its first own draw not finished */
    P1_LINE volatile u64 rd;                  /* W: P1 ring read position (A's p1_space reads it) */
    P1_LINE volatile LONG sleep, room_wait, sync_wait, parked;
    P1_LINE volatile long long n[P1S_N];      /* its copies of the capture's counters (added into [p1]) */
    volatile long long gn[P1G_N], in[P1I_N], cn[P1C_N];
    volatile long long an[ACW_N];
} p1_acw;
static p1_acw s_acw_w[ACUT_WMAX];
static struct {
    int on, k, block, lead, verify, spin_us, prio, wring_mb, min_cores, restart_self, no_restart, ready, wb_ring;
    int pin_lps[ACUT_WMAX];
    int n_sub, sub_shift;
    u64 sub_cap;
    P1_LINE volatile u64 wpub;                /* A -> W: P1 ring records before this are complete */
    u64 a_done_cache;                         /* A: rsx_live_draw_acut_done() as A last read it */
    int movie_seen;                           /* A: a batch skipped in movie mode since the last END */
    P1_LINE volatile LONG want_pub;           /* W -> A: publish at the next END (a SYNC hold) */
    P1_LINE volatile u64 r_done_n;            /* recorder: the last DRAWREF it merged */
    P1_LINE volatile LONG r_wwait;            /* recorder waits for a worker's record */
    P1_LINE volatile LONG run;                /* A -> W: workers capture (0: park) */
    volatile u32 epoch;                       /* A: bumped at each start */
    P1_LINE volatile LONG n_sleep;            /* workers asleep */
    P1_LINE volatile LONG fatal;              /* a check that must hold did not: A captures everything itself from now */
    u64 last_dref_n;                          /* A: the last draw handed to a worker (set before its lead cap) */
    volatile int fatal_done;                  /* A: fatal and every handed-out draw captured: the frontier is A's count */
    int nb_w;                                 /* A: whose draw context holds the last END's fetch state (-1: A's) */
    P1_LINE volatile long long an[ACA_N];
    P1_LINE volatile long long rn[ACR_N];
} s_acw;
extern volatile int g_acut_w_on;
static u8* p1_xw_reserve(const p1_cx* cx, u32 n);         /* rsx_acut.inc: a worker's / verify's record room */
static void p1_xw_commit(const p1_cx* cx, u8* p, u32 size);
static int p1_gsub_alloc(u32 n, u32* off, u64* end);       /* rsx_acut.inc: p1_gpd_alloc on the thread's sub-ring */
static void p1_gsub_signaled(u64 v);
static void p1_gsub_r_done(const p1_draw* d);
static void p1_gsub_create(void);
static u64 p1_rel_eff(void);
static void acw_wake_all(void);                           /* rsx_acut.inc: wake the sleeping workers */
static void p1_acut_init(void);
static void p1_acut_a_end(u32 method, u32 arg);
static void p1_acut_check(void);
static void p1_acut_start(void);
static void p1_acut_stop(void);
static void p1_r_dref(const p1_dref* r);
static void p1_acut_stats(double pf, long long wall_ms);

#define P1_MISS_N 16
static struct { void* ra; long long n; int said; } s_p1_miss[P1_MISS_N], s_p1_out[P1_MISS_N];
static volatile LONG s_p1_closed;

static LONGLONG p1_tsc(void) { return (LONGLONG)__rdtsc(); }
static LONGLONG p1_qpc(void) { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; }
static double p1_ms(long long tsc) { return s_p1_cfg.qpf ? (double)tsc * 1000.0 / (double)s_p1_cfg.qpf : 0.0; }
static int p1_env_int(const char* name, int dflt) { const char* e = getenv(name); return (e && *e) ? atoi(e) : dflt; }

static int p1_requested(void)
{
    static int r = -1;
    if (r < 0) { const char* e = getenv("P1"); r = e && e[0] == '1' && !e[1]; }
    return r;
}

/* ------------------------------------------------------------------ init */

static u8 s_p1_kind[RSX_DSP_NUM_REGS];   /* A's word effects: 0 store only, 1 vertex-constant fold, 2 program upload,
                                          * 3 BEGIN_END, 4 DRAW_ARRAYS, 5 DRAW_INDEX_ARRAY, 6 INLINE_ARRAY */
static void p1_init(void)
{
    g_p1_enabled = 0;
    s_fx_main.in = s_p1_in; s_fx_main.gn = s_p1_gn; s_fx_main.cn = s_p1_cn;   /* ACUT S3: where the main copy counts */
    if (!p1_requested()) return;
    const char* why = NULL;
    static char whyb[96];
    const char* k = getenv("P1_K");
    const char* sgn = getenv("LD_SURF_GUEST_NEWER");
    if (k && *k && atoi(k) != 1 && atoi(k) != 2) { snprintf(whyb, sizeof whyb, "P1_K=%s (1 or 2)", k); why = whyb; }
    else if (!ld_vertex_compact_payload())    why = "the vertex mode is not the compact payload";
    else if (ld_movie_composite_ui_enabled()) why = "RSX_MOVIE_COMPOSITE_UI";
    else if (g_ld_debug_layer_enabled)        why = "the D3D12 debug layer";
    else if (sgn && atoi(sgn) == 2)           why = "LD_SURF_GUEST_NEWER=2 (the write watch is A's)";
    else if (p1_env_int("LD_VTX_ASYNC", 0) > 0) why = "LD_VTX_ASYNC";
    else if (p1_env_int("LD_WB_SYNC", 0) > 0) why = "LD_WB_SYNC";
    else if (getenv("LD_VTX_RAW") && getenv("LD_VTX_RAW")[0] == '1') why = "LD_VTX_RAW";
    else if (getenv("LD_BLIT_TO_GUEST") && getenv("LD_BLIT_TO_GUEST")[0] == '1') why = "LD_BLIT_TO_GUEST";
    else if (getenv("WALK_PIPE") && getenv("WALK_PIPE")[0] == '1') why = "WALK_PIPE";
    else {
        /* Diagnostics that read converted vertices or guest memory on the translating side, test modes that use the
         * fetch's statics on the recorder, the ceiling modes, and modes with more than one renderer thread. */
        static const char* const off[] = { "RSX_DRAW_CSV", "LD_VTX_RECHECK", "LD_VTX_CACHE_PROBE", "LD_NULL_DRAW_AB",
                                           "P1_ACEIL", "LD_ZPROBE", "RSX_A010_GEOM", "LD_EDGE_NOREAD_AB", "LD_TRACE_PSO",
                                           "LD_SURF_GN_AB", "LD_TEXOFF_DBG", "LD_VB_DUMP", "LD_RECORDER", "LD_DRAW_PROF",
                                           "OCCL_MEASURE", "OCCL_TRACE", "GG2_WPROF", "GG2_CEIL_EDGEFREE", "GP_COVER",
                                           "GP_AB", "GP_CHECK", "GP_WRONG", "F240_P0", "LD_VTX_VERIFY", "W2_NOREAD_ALL" };
        for (u32 i = 0; i < sizeof off / sizeof off[0] && !why; i++) {
            const char* v = getenv(off[i]);
            if (v && *v && !(v[0] == '0' && !v[1])) why = off[i];
        }
        static const char* const on1[] = { "TEX_DIAG", "LD_TEX_DEDUP_VERIFY", "LD_TEX_BIND_MEMO" };
        for (u32 i = 0; i < sizeof on1 / sizeof on1[0] && !why; i++) {
            const char* v = getenv(on1[i]);
            if (v && v[0] == '1') why = on1[i];
        }
    }
    { const char* o = getenv("OCCL");
      if (o && (o[0] == '1' || o[0] == '2')) fprintf(stderr, "[p1] OCCL=%c forced off with P1=1 (reports read 0xFFFF)%c", o[0], 10); }
    { const char* q = getenv("LD_EQ_CHECK");
      if (q && (q[0] == '1' || q[0] == '2')) fprintf(stderr, "[p1] LD_EQ_CHECK=%c forced off with P1=1%c", q[0], 10); }
    if (why) { fprintf(stderr, "[p1] P1=1 but off: %s%c", why, 10); return; }
    s_p1_cfg.ab = p1_env_int("P1_AB", 0) == 1;
    s_p1_cfg.verify = p1_env_int("P1_VERIFY", 0) == 1;
    s_p1_cfg.depth = p1_env_int("P1_DEPTH", 1); if (s_p1_cfg.depth < 0) s_p1_cfg.depth = 0;
    s_p1_cfg.spin_us = p1_env_int("P1_SPIN_US", 5); if (s_p1_cfg.spin_us < 0) s_p1_cfg.spin_us = 0;
    s_p1_cfg.chunk = p1_env_int("P1_CHUNK", 400); if (s_p1_cfg.chunk < 1) s_p1_cfg.chunk = 1;
    s_p1_cfg.chunk_kb = p1_env_int("P1_CHUNK_KB", 1024); if (s_p1_cfg.chunk_kb < 16) s_p1_cfg.chunk_kb = 16;
    s_p1_cfg.ring_mb = p1_env_int("P1_RING_MB", 256);   /* p1fix: was 64 (a rooftop frame is ~55 MB of records) */
    s_p1_cfg.raw = p1_env_int("P1_RAW", 1) != 0;                  /* p1fix */
    s_p1_cfg.inl_live = p1_env_int("P1_INL_LIVE", 0) == 1;        /* p1fix */
    s_p1_cfg.pub_sync = p1_env_int("P1_PUB_SYNC", 0) == 1;        /* p1fix */
    s_p1_cfg.split = p1_env_int("P1_SPLIT", 8); if (s_p1_cfg.split < 0) s_p1_cfg.split = 0;   /* p1fix */
    if (s_p1_cfg.ring_mb < 16) s_p1_cfg.ring_mb = 16;
    if (s_p1_cfg.ring_mb > 1024) s_p1_cfg.ring_mb = 1024;
    s_p1_cfg.ring_mb = 1 << (31 - __builtin_clz((unsigned)s_p1_cfg.ring_mb));
    s_p1_cfg.blit = p1_env_int("P1_BLIT", 1) != 0;
    { const char* e = getenv("LD_BLIT_GUEST_SKIP"); s_p1_cfg.blit_skip = e && *e == '1'; }   /* as cellGcmSys.c reads it */
    s_p1_cfg.pin = p1_env_int("P1_PIN", 1);   /* p1k2: 2 = the free-core plan with K=1 too */
    s_p1_cfg.pin_lp = p1_env_int("P1_PIN_LP", -1);
    s_p1_cfg.prio_r = p1_env_int("P1_PRIO_R", 0);
    /* p1k2 (step 3) */
    s_p1_cfg.k = p1_env_int("P1_K", 1) == 2 ? 2 : 1;
    s_p1_cfg.cl = p1_env_int("P1_CL", 0) == 1 || s_p1_cfg.k > 1;
    s_p1_cfg.ck = s_p1_cfg.cl;
    s_p1_cfg.tls = p1_env_int("P1_TLS", 0) == 1;
    s_p1_cfg.dir_verify = p1_env_int("P1_DIR_VERIFY", 0) == 1;
    s_p1_cfg.dir = p1_env_int("P1_DIR", 0) == 1 || s_p1_cfg.dir_verify;
    s_p1_cfg.snap = s_p1_cfg.ck && p1_env_int("P1_SNAP", 1) != 0;
    /* gpdirect */
    s_p1_gpd.req = p1_env_int("P1_GPDIRECT", 0) == 1;
    s_p1_gpd.mb = p1_env_int("P1_GPD_MB", 256);
    if (s_p1_gpd.mb < 16) s_p1_gpd.mb = 16;
    if (s_p1_gpd.mb > 1024) s_p1_gpd.mb = 1024;
    s_p1_gpd.mb = 1 << (31 - __builtin_clz((unsigned)s_p1_gpd.mb));
    s_p1_gpd.wait_ms = p1_env_int("P1_GPD_WAIT_MS", 16); if (s_p1_gpd.wait_ms < 0) s_p1_gpd.wait_ms = 0;
    if (s_p1_gpd.wait_ms > 100) s_p1_gpd.wait_ms = 100;   /* (review) the wait serves only SENT messages: kept short */
    if (s_p1_gpd.req && s_p1_cfg.k > 1) {
        fprintf(stderr, "[p1gpd] P1_GPDIRECT=1 refused with P1_K=2 (K=1 only): pulled images go through the ring%c", 10);
        s_p1_gpd.req = 0;
    }
    /* gpcopy */
    s_p1_gpc.n = p1_env_int("P1_GPCOPY", 0);
    if (s_p1_gpc.n < 0) s_p1_gpc.n = 0;
    if (s_p1_gpc.n > P1_GPC_MAX) s_p1_gpc.n = P1_GPC_MAX;
    s_p1_gpc.nt = p1_env_int("P1_GPNT", 0) == 1;
    if ((s_p1_gpc.n || s_p1_gpc.nt) && !s_p1_gpd.req) {
        fprintf(stderr, "[p1gpc] P1_GPCOPY / P1_GPNT need P1_GPDIRECT=1 (and K=1): off%c", 10);
        s_p1_gpc.n = 0; s_p1_gpc.nt = 0;
    }
    s_p1_gpc.spin_us = p1_env_int("P1_GPC_SPIN_US", 20); if (s_p1_gpc.spin_us < 0) s_p1_gpc.spin_us = 0;
    s_p1_gpc.split = p1_env_int("P1_GPC_SPLIT_KB", 32); if (s_p1_gpc.split < 1) s_p1_gpc.split = 1;
    if (s_p1_gpc.split > 4096) s_p1_gpc.split = 4096;
    s_p1_gpc.split <<= 10;
    s_p1_gpc.min = p1_env_int("P1_GPC_MIN", 256); if (s_p1_gpc.min < 0) s_p1_gpc.min = 0;
    s_p1_gpc.pin = p1_env_int("P1_GPC_PIN", 1);
    s_p1_gpc.prio = p1_env_int("P1_GPC_PRIO", 0);
    /* ACUT S1: P1_IBDIRECT (needs P1_GPDIRECT's ring), P1_IBD_VERIFY; ACUT_TEXMEMO, ACUT_TEXMEMO_VERIFY */
    s_p1_acut.ibd_verify = p1_env_int("P1_IBD_VERIFY", 0) == 1;
    s_p1_acut.ibd = p1_env_int("P1_IBDIRECT", 0) == 1 || s_p1_acut.ibd_verify;
    if (s_p1_acut.ibd && !s_p1_gpd.req) {
        fprintf(stderr, "[acut] P1_IBDIRECT needs P1_GPDIRECT=1 (its ring; K=1): off%c", 10);
        s_p1_acut.ibd = s_p1_acut.ibd_verify = 0;
    }
    if (s_p1_cfg.verify && s_p1_acut.ibd) s_p1_acut.ibd_verify = 1;   /* P1_VERIFY's index checks read the record's copy */
    s_p1_acut.tm_verify = p1_env_int("ACUT_TEXMEMO_VERIFY", 0) == 1;
    s_p1_acut.tm = p1_env_int("ACUT_TEXMEMO", 0) == 1 || s_p1_acut.tm_verify;
    s_p1_acut.tm_refresh = getenv("RSX_NO_TEX_REFRESH") ? 0 : 1;   /* (p1_a_tex's own reading of both) */
    { const char* e = getenv("LD_TEX_INTRAFRAME"); s_p1_acut.tm_intra = !(e && e[0] == '0'); }
    if (s_p1_acut.ibd || s_p1_acut.tm)
        fprintf(stderr, "[acut] S1 on A: P1_IBDIRECT %s, ACUT_TEXMEMO %s%c",
                s_p1_acut.ibd ? (s_p1_acut.ibd_verify ? "on + verify (the record keeps a copy, compared)" : "on") : "off",
                s_p1_acut.tm ? (s_p1_acut.tm_verify ? "on + verify (every hit run the full way too)" : "on") : "off", 10);
    p1_acut_init();   /* ACUT S3: ACUT_W (rsx_acut.inc; one line when asked for) */
    for (int r = 0; r < P1_KMAX; r++) { s_p1_cfg.pin_lps[r] = -1; s_p1_cfg.r_mask[r] = 0; }
    { const char* e = getenv("P1_PIN_LPS");
      for (int r = 0; e && *e && r < P1_KMAX; r++) {
          s_p1_cfg.pin_lps[r] = atoi(e);
          while (*e && *e != ',') e++;
          if (*e == ',') e++;
      } }
    s_p1_cks.holder = -1;
    s_p1_cfg.want = 1;
    for (u32 i = 0; i < RSX_DSP_NUM_REGS; i++) {
        const u32 m = i << 2;
        u8 kk = 0;
        if ((m >= 0x1500u && m < 0x1A00u) || (m >= 0x1E40u && m < 0x1E80u) || (m >= 0x0A80u && m < 0x0B00u)) kk = 1;
        if (m >= 0x0B80u && m < 0x0C00u) kk = 2;
        if (m == 0x1808u) kk = 3;
        else if (m == 0x1814u) kk = 4;
        else if (m == 0x1824u) kk = 5;
        else if (m == 0x1818u) kk = 6;
        s_p1_kind[i] = kk;
    }
    { LARGE_INTEGER f, q0, q1; QueryPerformanceFrequency(&f);   /* TSC ticks per second, against QPC over 20 ms */
      QueryPerformanceCounter(&q0); const unsigned long long r0 = __rdtsc();
      Sleep(20);
      QueryPerformanceCounter(&q1); const unsigned long long r1 = __rdtsc();
      s_p1_cfg.qpf = (LONGLONG)((double)(r1 - r0) * (double)f.QuadPart / (double)(q1.QuadPart - q0.QuadPart));
      s_p1_cfg.qpc_f = f.QuadPart; }
    g_p1_enabled = 1;
    fprintf(stderr, "[p1] step 3 (p1k2): K=%d, %s, TL globals %s, A-DIR %s, snapshots %s%s%c", s_p1_cfg.k,
            s_p1_cfg.ck ? (s_p1_cfg.cl && p1_env_int("P1_CL", 0) == 1 ? "chunk lists (P1_CL=1)" : "chunk lists (forced by K=2)") :
            "one list per frame (step 2)", s_p1_cfg.tls ? "per recorder (P1_TLS=1)" : "shared (as step 2)",
            s_p1_cfg.dir_verify ? "on + verify" : s_p1_cfg.dir ? "on" : "off", s_p1_cfg.snap ? "per chunk" : "off",
            s_p1_cfg.k > 1 ? "; K=2 FALLBACK: chunks translated one at a time in chunk order (the baton)" : "", 10);
    fprintf(stderr, "[p1] on (K=%d)%s%s: depth %d, ring %d MB, chunk %d draws / %d KB, spin %d us, blit answers %s, "
                    "recorder pin %s%c",
            s_p1_cfg.k, s_p1_cfg.ab ? ", A/B" : "", s_p1_cfg.verify ? ", VERIFY" : "", s_p1_cfg.depth, s_p1_cfg.ring_mb, s_p1_cfg.chunk,
            s_p1_cfg.chunk_kb, s_p1_cfg.spin_us, !s_p1_cfg.blit_skip ? "not needed (LD_BLIT_GUEST_SKIP off)" :
            s_p1_cfg.blit ? "exact (A drains)" : "\"not copied\" (kept)",
            s_p1_cfg.pin_lp >= 0 ? "one LP" : (s_p1_cfg.k > 1 || s_p1_cfg.pin == 2) && s_p1_cfg.pin ? "own free cores (p1k2 plan)" :
            s_p1_cfg.pin ? "off A's core" : "off", 10);
    fprintf(stderr, "[p1] p1fix: non-pulled draws %s, inline draws %s, labels %s, split timers %s%c",
            s_p1_cfg.raw ? "raw spans (the recorder converts)" : "converted on A (P1_RAW=0)",
            s_p1_cfg.inl_live ? "live + drain (P1_INL_LIVE=1)" : "captured on A", s_p1_cfg.pub_sync ? "publish (P1_PUB_SYNC=1)" :
            "do not publish", s_p1_cfg.split == 0 ? "off" : s_p1_cfg.split == 1 ? "every draw / packet" : "1 draw / packet in P1_SPLIT", 10);
}

/* ------------------------------------------------------------------ ring */

/* Everything committed so far goes to the recorder. why: P1_PUB_* (counted only when something new went). p1fix: one
 * store when nothing is new; the wake only when the recorder sleeps. */
static void p1_publish(int why)
{
    if (__builtin_expect(g_acut_w_on, 0)) {   /* ACUT S3: the workers too (A may wait on them next: wake the sleeping ones) */
        __atomic_store_n(&s_acw.wpub, s_p1_ring.w, __ATOMIC_RELEASE);
        acw_wake_all();
    }
    if (s_p1_ring.w == s_p1_ring.pub_w) return;   /* nothing new (pub == pub_w): a sleeping recorder has nothing to do */
    if (__builtin_expect(s_p1_gpc.a_nt_dirty, 0)) { _mm_sfence(); s_p1_gpc.a_nt_dirty = 0; }   /* P1_GPNT: A's streaming stores first */
    const LONGLONG t0 = p1_tsc();
    __atomic_store_n(&s_p1_ring.pub, s_p1_ring.w, __ATOMIC_SEQ_CST);
    s_p1_n[P1S_PUBS]++; s_p1_n[P1S_PUB_DRAWS] += s_p1_ring.pub_draws; s_p1_n[P1S_PUB_WHY + (why & 7)]++;
    s_p1_n[P1S_PUB_BULK] += (long long)s_p1_ring.pub_bulk;
    if (!s_p1_ring.lag_t0) { s_p1_ring.lag_pos = s_p1_ring.w; __atomic_store_n(&s_p1_ring.lag_t0, t0, __ATOMIC_RELEASE); }
    s_p1_cks.draws += s_p1_ring.pub_draws; s_p1_cks.bulk += s_p1_ring.pub_bulk;   /* p1k2: the open chunk's so far */
    s_p1_ring.pub_w = s_p1_ring.w; s_p1_ring.pub_draws = 0; s_p1_ring.pub_bulk = 0;
    if (s_p1_cfg.ck) p1_r_wake_all();   /* p1k2: the chunk recorders */
    else if (__atomic_load_n(&s_p1_ring.r_sleep, __ATOMIC_SEQ_CST) && InterlockedExchange(&s_p1_ring.r_sleep, 0)) {
        SetEvent(s_p1_ring.r_ev);
        s_p1_n[P1S_WAKES]++;
    }
    s_p1_n[P1S_T_PUB] += p1_tsc() - t0;
}
/* A chunk is full: P1_CHUNK draws, or P1_CHUNK_KB of log since the last publish. p1fix: the log is the ring bytes
 * minus the bulk payload (vertex bytes, pulled images, raw spans, indices, texture / program bytes: pub_bulk), as the
 * design's 1 MB meant it; with the payload counted a rooftop chunk was ~90 draws. */
static void p1_a_cut(int why);
static void p1_publish_chunk(void)
{
    if (s_p1_cfg.ck) {   /* p1k2: chunk mode: the same sizes, counted from the chunk's start (passes publish too) */
        const u64 d = s_p1_cks.draws + s_p1_ring.pub_draws;
        const u64 bulk = s_p1_cks.bulk + s_p1_ring.pub_bulk;
        if (d >= (u64)s_p1_cfg.chunk) { p1_a_cut(P1_PUB_DRAWS); return; }
        if (s_p1_ring.w - s_p1_cks.w0 - bulk >= ((u64)s_p1_cfg.chunk_kb << 10)) p1_a_cut(P1_PUB_KB);
        return;
    }
    if (s_p1_ring.pub_draws >= (u32)s_p1_cfg.chunk) { p1_publish(P1_PUB_DRAWS); return; }
    if (s_p1_ring.w - s_p1_ring.pub_w - s_p1_ring.pub_bulk >= ((u64)s_p1_cfg.chunk_kb << 10)) p1_publish(P1_PUB_KB);
}

/* A's sleep while it waits for the recorder (1 ms at most). A is the game window's thread: messages other threads
 * SEND it meanwhile (DXGI inside the recorder's Present) are dispatched here; past 16 ms it services the window
 * fully (rsx_null_backend_pump_messages), as the serial flush wait does. */
static void p1_a_sleep(LONGLONG since)
{
    if (MsgWaitForMultipleObjects(1, &s_p1_ring.a_ev, FALSE, 1, QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1) {
        MSG m;
        PeekMessageA(&m, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
    }
    if (p1_tsc() - since > s_p1_cfg.qpf / 62) {
        s_p1_n[P1S_A_PUMPS]++;
        if (rsx_null_backend_pump_messages() < 0) InterlockedExchange(&s_p1_closed, 1);
    }
}
static int p1_pump_messages(void)
{
    if (t_p1_role == P1_ROLE_R) return s_p1_closed ? -1 : 0;   /* A services the window (p1_a_sleep) */
    return rsx_null_backend_pump_messages();
}
#define P1_A_WAIT_UNTIL(cond)                                                       \
    do {                                                                            \
        if (!(cond)) {                                                              \
            p1_publish(P1_PUB_WAIT);                                                \
            for (int spin_ = 0; spin_ < 256 && !(cond); spin_++) _mm_pause();       \
            const LONGLONG since_ = p1_tsc();                                       \
            while (!(cond)) {                                                       \
                InterlockedExchange(&s_p1_ring.a_wait, 1);                          \
                if (cond) break;                                                    \
                p1_a_sleep(since_);                                                 \
            }                                                                       \
            InterlockedExchange(&s_p1_ring.a_wait, 0);                              \
        }                                                                           \
    } while (0)

static void p1_space(u64 n)
{
    /* p1fix: the recorder's position as A last read it first (its line is the recorder's: reading it on every reserve
     * cost A a cross-core miss per record) */
    if (s_p1_ring.w + n - s_p1_ring.rel_seen <= s_p1_ring.cap) return;
    s_p1_n[P1S_REL_READS]++;
    s_p1_ring.rel_seen = p1_rel_eff();   /* ACUT S3: the recorder's release, or a worker's read position if lower */
    if (s_p1_ring.w + n - s_p1_ring.rel_seen <= s_p1_ring.cap) return;
    const LONGLONG t0 = p1_tsc();
    P1_A_WAIT_UNTIL(s_p1_ring.w + n - p1_rel_eff() <= s_p1_ring.cap);
    s_p1_ring.rel_seen = p1_rel_eff();
    s_p1_n[P1S_W_RING_T] += p1_tsc() - t0;
    s_p1_n[P1S_W_RING_N]++;
}
/* n contiguous bytes at the write position (a PAD to the ring's end first when they do not fit before it). */
static u8* p1_reserve(u32 n)
{
    const u64 off = s_p1_ring.w & s_p1_ring.mask;
    if (off + n > s_p1_ring.cap) {
        const u32 pad = (u32)(s_p1_ring.cap - off);
        p1_space(pad);
        p1_hdr* h = (p1_hdr*)(s_p1_ring.buf + off);
        h->op = P1_OP_PAD; h->size = pad; h->seq = 0;
        s_p1_ring.w += pad;
    }
    p1_space(n);
    return s_p1_ring.buf + (s_p1_ring.w & s_p1_ring.mask);
}
static void p1_commit(u8* p, u32 op, u32 size)
{
    p1_hdr* h = (p1_hdr*)p;
    h->op = op; h->size = size; h->seq = ++s_p1_ring.seq;
    s_p1_ring.w += size;
    s_p1_n[P1S_RECORDS]++;
    s_p1_n[P1S_BYTES] += size;
}
static void p1_mb_close(void)
{
    if (!s_p1_wa.mb) return;
    p1_mb* m = (p1_mb*)s_p1_wa.mb;
    m->n = s_p1_wa.mb_n;
    s_p1_n[P1S_WORDS] += s_p1_wa.mb_n - s_p1_wa.mb_pk_pairs;   /* p1fix: single words, counted per batch */
    p1_commit(s_p1_wa.mb, P1_OP_MB, P1_A16(P1_MB_HEAD + s_p1_wa.mb_n * 8u));
    s_p1_wa.mb = NULL;
}
static inline u32* p1_mb_room(u32 pairs)
{
    if (s_p1_wa.mb && s_p1_wa.mb_n + pairs > P1_MB_MAX) { p1_mb_close(); p1_publish_chunk(); }
    if (!s_p1_wa.mb) { s_p1_wa.mb = p1_reserve(P1_MB_BYTES); s_p1_wa.mb_n = 0; s_p1_wa.mb_pk_pairs = 0; }
    u32* p = (u32*)(s_p1_wa.mb + P1_MB_HEAD) + 2u * s_p1_wa.mb_n;
    s_p1_wa.mb_n += pairs;
    return p;
}

/* Everything so far done by the recorder. */
static void p1_a_drain(void)
{
    if (__builtin_expect(g_p1_gpc_on, 0)) p1_gpc_fence(P1GC_P1);   /* gpcopy: A may act on the recorder's answer next */
    p1_mb_close();
    p1_publish(P1_PUB_WAIT);
    /* (ACUT S3: a worker may still replay records the recorder is done with: A's free space is p1_rel_eff's) */
    if (__atomic_load_n(&s_p1_ring.rel, __ATOMIC_ACQUIRE) == s_p1_ring.w) {
        s_p1_ring.rel_seen = __builtin_expect(g_acut_w_on, 0) ? p1_rel_eff() : s_p1_ring.w;
        return;
    }
    const LONGLONG t0 = p1_tsc();
    P1_A_WAIT_UNTIL(__atomic_load_n(&s_p1_ring.rel, __ATOMIC_ACQUIRE) == s_p1_ring.w);
    s_p1_ring.rel_seen = __builtin_expect(g_acut_w_on, 0) ? p1_rel_eff() : s_p1_ring.w;
    s_p1_n[P1S_W_DRAIN_T] += p1_tsc() - t0;
    s_p1_n[P1S_W_DRAIN_N]++;
}
/* One record with a few argument words. p1fix: published only when why >= 0 (flips / presents); a blit or resolve
 * goes with the chunk (a blit whose answer A needs drains anyway). */
static void p1_a_push(u32 op, const u32* args, u32 n, int why)
{
    p1_mb_close();
    const u32 size = P1_A16(16u + n * 4u);
    u8* p = p1_reserve(size);
    if (n) memcpy(p + 16, args, n * 4u);
    p1_commit(p, op, size);
    if (why == P1_PUB_FLIP && s_p1_cfg.ck) p1_a_cut(why);   /* p1k2: a flip ends a chunk */
    else if (why >= 0) p1_publish(why);
    else p1_publish_chunk();
}
static void p1_a_push_args(u32 op, const u32* args, u32 n) { p1_a_push(op, args, n, -1); }   /* resolves (rsx_live_draw.c) */

/* ------------------------------------------------- gpdirect (P1_GPDIRECT=1) */

/* A, at P1's first start (the recorder is idle; g.dev is up): the UPLOAD-heap ring, mapped for good. Failing: one line,
 * every pulled image takes the record path (counted "no ring"). */
static void p1_gpc_create(void);   /* gpcopy */
static void p1_gpd_create(void)
{
    s_p1_gpd.tried = 1;
    s_p1_gpd.cap = (u64)s_p1_gpd.mb << 20;
    s_p1_gpd.mask = s_p1_gpd.cap - 1u;
    s_p1_gpd.ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    ID3D12Resource* r = NULL;
    void* m = NULL;
    int wb_ring = 0;
    if (s_acw.on && s_acw.verify && g.dev && g.fence && s_p1_gpd.ev) {
        /* ACUT_VERIFY only: try a CPU-cached GPU-visible custom heap so verify readback does not crawl at WC speed. */
        D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp);
        hp.Type = D3D12_HEAP_TYPE_CUSTOM;
        hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
        hp.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
        D3D12_RESOURCE_DESC rd; memset(&rd, 0, sizeof rd);
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = s_p1_gpd.cap + P1_GPD_SLACK; rd.Height = 1;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (SUCCEEDED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                             D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                                                             &IID_ID3D12Resource, (void**)&r)) &&
            r && SUCCEEDED(r->lpVtbl->Map(r, 0, NULL, &m)) && m) {
            wb_ring = 1;
        } else {
            if (r) r->lpVtbl->Release(r);
            r = NULL; m = NULL;
        }
    }
    D3D12_RANGE none; none.Begin = 0; none.End = 0;   /* the CPU reads nothing back */
    if (!r) {
        r = g.dev && g.fence && s_p1_gpd.ev ?
            gp_buffer(D3D12_HEAP_TYPE_UPLOAD, s_p1_gpd.cap + P1_GPD_SLACK + ld_vk_ring_room(), D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ) : NULL;
        if (!r || FAILED(r->lpVtbl->Map(r, 0, &none, &m)) || !m) {
            if (r) r->lpVtbl->Release(r);
            fprintf(stderr, "[p1gpd] off: no %d MB upload ring (pulled images go through the record)%c", s_p1_gpd.mb, 10);
            return;
        }
    }
    s_acw.wb_ring = wb_ring;
    s_p1_gpd.res = r;
    s_p1_gpd.map = (u8*)m;
    s_p1_gpd.va = r->lpVtbl->GetGPUVirtualAddress(r);
    s_p1_gpd.w = s_p1_gpd.retired = 0;
    __atomic_store_n(&s_p1_gpd.r_done, 0, __ATOMIC_SEQ_CST);
    if (s_acw.on) p1_gsub_create();   /* ACUT S3: the ring in K + 1 sub-rings (rsx_acut.inc) */
    __atomic_store_n(&g_p1_gpd_on, 1, __ATOMIC_SEQ_CST);
    if (s_p1_acut.ibd) __atomic_store_n(&g_p1_ibd_on, 1, __ATOMIC_SEQ_CST);   /* ACUT P1_IBDIRECT: the same ring */
    fprintf(stderr, "[p1gpd] on: pulled images straight into a %d MB upload ring (A writes, the recorder binds it), "
                    "full-ring wait %d ms at most%s%s%c", s_p1_gpd.mb, s_p1_gpd.wait_ms,
            s_p1_cfg.verify ? ", P1_VERIFY: a record copy too, compared" : "",
            wb_ring ? ", ACUT_VERIFY: custom WRITE_BACK L0 ring"
                    : (s_acw.on && s_acw.verify ? ", ACUT_VERIFY: upload ring fallback (MOVNTDQA)" : ""), 10);
    if (s_p1_gpc.n) p1_gpc_create();   /* gpcopy: the copy workers (defined below) */
    else if (s_p1_gpc.nt) fprintf(stderr, "[p1gpc] P1_GPNT=1: A writes the images with non-temporal stores%c", 10);
}
/* After Signal(v) of a list holding every draw the recorder has finished so far (ld_flush, P1_CL's chunk submit, OCCL's
 * early submit; whoever translates). Positions before r_done are free once v is reached. Queue full: the newest entry
 * takes (v, r_done) (a later fence for more bytes: still safe). */
static void p1_gpd_signaled(u64 v)
{
    if (__builtin_expect(s_acw.on, 0)) { p1_gsub_signaled(v); return; }   /* ACUT S3: per sub-ring */
    const u64 pos = __atomic_load_n(&s_p1_gpd.r_done, __ATOMIC_ACQUIRE);
    AcquireSRWLockExclusive(&s_p1_gpd.lk);
    if (pos != s_p1_gpd.pushed) {
        if (s_p1_gpd.qn < P1_GPD_QN) {
            const u32 i = (s_p1_gpd.qh + s_p1_gpd.qn) % P1_GPD_QN;
            s_p1_gpd.q[i].fence = v; s_p1_gpd.q[i].pos = pos;
            s_p1_gpd.qn++;
        } else {
            const u32 i = (s_p1_gpd.qh + s_p1_gpd.qn - 1u) % P1_GPD_QN;
            s_p1_gpd.q[i].fence = v; s_p1_gpd.q[i].pos = pos;
            s_p1_gn[P1G_COALESCE]++;
        }
        s_p1_gpd.pushed = pos;
        s_p1_gn[P1G_SIGNALS]++;
    }
    ReleaseSRWLockExclusive(&s_p1_gpd.lk);
}
/* A: the entries whose fence the GPU passed free their positions. Returns the oldest pending fence (0: none). */
static u64 p1_gpd_poll(void)
{
    u64 oldest = 0;
    s_p1_gn[P1G_POLLS]++;
    AcquireSRWLockExclusive(&s_p1_gpd.lk);
    if (s_p1_gpd.qn) {
        const u64 done = g.fence ? g.fence->lpVtbl->GetCompletedValue(g.fence) : 0;
        while (s_p1_gpd.qn && s_p1_gpd.q[s_p1_gpd.qh].fence <= done) {
            s_p1_gpd.retired = s_p1_gpd.q[s_p1_gpd.qh].pos;
            s_p1_gpd.qh = (s_p1_gpd.qh + 1u) % P1_GPD_QN;
            s_p1_gpd.qn--;
        }
        if (s_p1_gpd.qn) oldest = s_p1_gpd.q[s_p1_gpd.qh].fence;
    }
    ReleaseSRWLockExclusive(&s_p1_gpd.lk);
    return oldest;
}
/* A: room for an n-byte image. 1: it goes to [*off, *off + n) of the ring, *end is its end position. 0: today's path
 * (counted by reason). Waits (counted, timed, P1_GPD_WAIT_MS at most) only when the ring is full. */
static int p1_gpd_alloc(u32 n, u32* off, u64* end)
{
    if (__builtin_expect(s_acw.on, 0)) return p1_gsub_alloc(n, off, end);   /* ACUT S3: the thread's sub-ring */
    if (!n) { s_p1_gn[P1G_FB_EMPTY]++; return 0; }
    const u64 sz = ((u64)n + P1_GPD_ALIGN - 1u) & ~(u64)(P1_GPD_ALIGN - 1u);
    if (sz > s_p1_gpd.cap / 4u) { s_p1_gn[P1G_FB_BIG]++; return 0; }
    u64 w = s_p1_gpd.w;
    const u64 o = w & s_p1_gpd.mask;
    if (o + sz > s_p1_gpd.cap) w += s_p1_gpd.cap - o;   /* never split an image: the rest of the ring is skipped */
    const u64 e = w + sz;
    /* the retire position refreshed once per 1/16 of the ring too (~2 a frame), so the high-water is near the truth */
    if ((s_p1_gpd.w ^ e) & ~(s_p1_gpd.cap / 16u - 1u)) p1_gpd_poll();
    if (e - s_p1_gpd.retired > s_p1_gpd.cap) {
        u64 oldest = p1_gpd_poll();
        if (e - s_p1_gpd.retired > s_p1_gpd.cap) {
            if (s_p1_gpd.starved || !s_p1_gpd.wait_ms) { s_p1_gn[P1G_FB_FULL]++; return 0; }
            /* (review) no Signal pending: only a later submit frees space, and with one list per frame that is the
             * present, which needs this frame's flip from A: a wait could only time out. Today's path at once. */
            if (!oldest) { s_p1_gn[P1G_FB_FULL]++; return 0; }
            p1_publish(P1_PUB_WAIT);   /* the recorder can finish (and submit) what A gave it */
            const LONGLONG t0 = p1_tsc(), lim = s_p1_cfg.qpf / 1000 * s_p1_gpd.wait_ms;
            while (e - s_p1_gpd.retired > s_p1_gpd.cap && p1_tsc() - t0 < lim) {
                if (oldest && SUCCEEDED(g.fence->lpVtbl->SetEventOnCompletion(g.fence, oldest, s_p1_gpd.ev))) {
                    /* the GPU's progress alone frees it; messages SENT to the window meanwhile are served */
                    if (MsgWaitForMultipleObjects(1, &s_p1_gpd.ev, FALSE, 1, QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1) {
                        MSG msg;
                        PeekMessageA(&msg, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
                    }
                } else p1_a_sleep(t0);   /* nothing submitted yet: the recorder's next submit */
                oldest = p1_gpd_poll();
                if (!oldest) break;   /* (review) every pending fence passed and still full: nothing more to wait on */
            }
            s_p1_gn[P1G_W_T] += p1_tsc() - t0;
            s_p1_gn[P1G_W_N]++;
            if (e - s_p1_gpd.retired > s_p1_gpd.cap) { s_p1_gpd.starved = 1; s_p1_gn[P1G_FB_FULL]++; return 0; }
        }
    }
    s_p1_gpd.starved = 0;
    s_p1_gpd.w = e;
    *off = (u32)(w & s_p1_gpd.mask);
    *end = e;
    const long long fl = (long long)(e - s_p1_gpd.retired);
    if (fl > s_p1_gpd.hw) s_p1_gpd.hw = fl;
    return 1;
}

/* ------------------------------------------------- ACUT S1 C1: P1_IBDIRECT */

/* A, inside the fetch (w2_idx_collect, before its index pass): room for n 16-bit indices in gpdirect's ring (the same
 * allocator, 64-aligned, never split, fence-retired with the images). NULL: today's staging copy (counted). The pass
 * writes there sequentially, never reads it back on the hot path (write-combined memory). Not yet the draw's: only
 * p1_a_ibd_keep (the pass and the range checks succeeded) makes p1_a_end use it; room taken and not kept is skipped
 * (it retires with the next draw's position: positions only rise, r_done is the end of the last draw recorded). */
/* ACUT S3: the current draw's state is the thread's (t_fx: A's, or a capture worker's in its own sub-ring); ACUT_VERIFY's
 * second capture on A writes into a CPU scratch (p1_gsub_map). */
static u8* p1_gsub_map(u32 off);
static u16* p1_a_ibd_take(u32 n)
{
    p1_fx* const fx = t_fx;
    fx->ibd_ok = 0;
    if (!p1_role_aw() || !s_p1_gpd.map || !n) return NULL;
    u32 off; u64 end;
    if (!p1_gpd_alloc(n * 2u, &off, &end)) { fx->in[P1I_FB_ALLOC]++; return NULL; }   /* (its reason: [p1gpd] fallbacks) */
    fx->ibd_cur = (u16*)(__builtin_expect(s_acw.on, 0) ? p1_gsub_map(off) : s_p1_gpd.map + off);
    fx->ibd_off = off; fx->ibd_end = end; fx->ibd_n = n;
    fx->in[P1I_TAKES]++;
    return fx->ibd_cur;
}
/* The pass succeeded: the indices are the draw's. 1: P1_IBD_VERIFY / P1_VERIFY -- make today's staging copy as well
 * (the record carries it as today; the recorder compares the ring with it). */
static int p1_a_ibd_keep(void)
{
    t_fx->ibd_ok = 1;
    if (t_p1_role != P1_ROLE_W) s_p1_gpc.a_nt_dirty = 1;   /* an sfence before the next publish (a worker: always) */
    return s_p1_acut.ibd_verify;
}
/* The recorder: a P1_D_IBD draw bound at A's ring (1), or drawn another way (0: the ring's bytes read as w2_ib). */
static void p1_r_ibd_note(int bound) { s_p1_in[bound ? P1I_R_BOUND : P1I_R_UNBOUND]++; }

/* ------------------------------------------- gpcopy (P1_GPCOPY=n) / P1_GPNT=1 */

/* P1_GPNT: [dst, dst + len) <- src, then `zeros` zero bytes, with streaming stores. dst is 16-aligned (the ring's
 * images are 64-aligned, their groups 16-aligned). With zeros the end is rounded up to 16 (the gap to the next
 * 16-aligned group or the constants: bytes the image leaves undefined); without, an end that is not 16-aligned is
 * written with plain stores (split pieces end on 64-byte addresses, so it does not happen). The source is never read
 * past src + len. The caller fences (sfence) before anyone else may look. */
#if !defined(PS3_NO_AVX2)
__attribute__((target("avx2")))
#endif
static void p1_nt_put(u8* dst, const u8* src, u32 len, u32 zeros)
{
    u8* const de = dst + len;
    u8* end = de + zeros;
    if (zeros) end = (u8*)(((uintptr_t)end + 15u) & ~(uintptr_t)15u);
    u8* const end16 = (u8*)((uintptr_t)end & ~(uintptr_t)15u);
    u8* d = dst;
    const u8* s = src;
    while (d < end16) {
        const intptr_t avail = de - d;
#if !defined(PS3_NO_AVX2)
        if (!((uintptr_t)d & 31u) && avail >= 64 && end16 - d >= 64) {
            _mm_prefetch((const char*)s + 768, _MM_HINT_T0);
            const __m256i a = _mm256_loadu_si256((const __m256i*)s);
            const __m256i b = _mm256_loadu_si256((const __m256i*)(s + 32));
            _mm256_stream_si256((__m256i*)d, a);
            _mm256_stream_si256((__m256i*)(d + 32), b);
            d += 64; s += 64;
            continue;
        }
#endif
        __m128i v;
        if (avail >= 16) v = _mm_loadu_si128((const __m128i*)s);
        else if (avail > 0) {
            __declspec(align(16)) u8 t[16];
            memset(t, 0, sizeof t);
            memcpy(t, s, (size_t)avail);
            v = _mm_load_si128((const __m128i*)t);
        } else v = _mm_setzero_si128();
        _mm_stream_si128((__m128i*)d, v);
        d += 16; s += 16;
    }
    if (d < end) {   /* (no zeros and an end that is not 16-aligned: plain stores) */
        const intptr_t avail = de - d;
        const size_t nb = (size_t)(end - d);
        if (avail >= (intptr_t)nb) memcpy(d, s, nb);
        else {
            if (avail > 0) memcpy(d, s, (size_t)avail);
            memset(d + (avail > 0 ? avail : 0), 0, nb - (size_t)(avail > 0 ? avail : 0));
        }
    }
}
/* One group (or piece) into the GPU ring: P1_GPNT's streaming stores, else today's memcpy + memset. */
static inline void p1_gp_put(u8* dst, const u8* src, u32 len, u32 zeros)
{
    if (s_p1_gpc.nt) { p1_nt_put(dst, src, len, zeros); return; }
    memcpy(dst, src, len);
    if (zeros) memset(dst + len, 0, zeros);
}
static void p1_a_gp_image(u8* dst);
/* gpdirect's image into the GPU ring, written by A (P1_GPCOPY off): today's p1_a_gp_image, or P1_GPNT's stores. */
static void p1_a_gp_image_ring(u8* dst)
{
    if (!s_p1_gpc.nt) { p1_a_gp_image(dst); return; }
    for (u32 i = 0; i < dc.gp_n_grp; i++) p1_nt_put(dst + dc.gp_dst[i], dc.gp_src[i], dc.gp_bytes[i], 32u);
    if (dc.gp_n_const) p1_nt_put(dst + dc.gp_const_at, (const u8*)dc.gp_const, 16u * dc.gp_n_const, 32u);
    if (t_p1_role != P1_ROLE_W) s_p1_gpc.a_nt_dirty = 1;   /* (ACUT S3: a worker sfences before every publish) */
    t_fx->cn[P1C_NT_IMG]++; t_fx->cn[P1C_NT_BYTES] += dc.gp_total;
}

/* Take the next posted job (any thread). 1: *t is ours. */
static int p1_gpc_take(u64* t)
{
    u64 c = __atomic_load_n(&s_p1_gpc.claim, __ATOMIC_ACQUIRE);
    for (;;) {
        if (c >= __atomic_load_n(&s_p1_gpc.posted, __ATOMIC_ACQUIRE)) return 0;
        if (__atomic_compare_exchange_n(&s_p1_gpc.claim, &c, c + 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { *t = c; return 1; }
    }
}
/* Run job t: the bytes, the stores drained (sfence: write-combined / streaming stores visible before done), done. */
static u32 p1_gpc_run(u64 t)
{
    p1_gpc_job* j = &s_p1_gpc.q[t & (P1_GPC_QN - 1u)];
    u8* const dst = j->dst;
    const u8* const src = j->src;
    const u32 len = j->len, zeros = j->zeros;
    p1_gp_put(dst, src, len, zeros);
    _mm_sfence();
    __atomic_store_n(&j->done, t + 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&s_p1_gpc.done_n, 1u, __ATOMIC_ACQ_REL);
    return len;
}
static DWORD WINAPI p1_gpc_main(void* arg)
{
    const int w = (int)(intptr_t)arg;
    p1_gpc_w* me = &s_p1_gpw[w];
    if (s_p1_gpc.mask[w] && SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)s_p1_gpc.mask[w]))
        fprintf(stderr, "[p1gpc] worker %d affinity 0x%llX%c", w, (unsigned long long)s_p1_gpc.mask[w], 10);
    if (s_p1_gpc.prio == 1) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    const LONGLONG spin = s_p1_cfg.qpf / 1000000 * s_p1_gpc.spin_us;
    for (;;) {
        u64 t;
        if (p1_gpc_take(&t)) {
            const LONGLONG t0 = p1_tsc();
            const u32 n = p1_gpc_run(t);
            me->busy_t += p1_tsc() - t0; me->jobs++; me->bytes += n;
            continue;
        }
        const LONGLONG s0 = p1_tsc();
        int got = 0;
        while (p1_tsc() - s0 < spin) {
            if (__atomic_load_n(&s_p1_gpc.claim, __ATOMIC_RELAXED) < __atomic_load_n(&s_p1_gpc.posted, __ATOMIC_ACQUIRE)) { got = 1; break; }
            _mm_pause();
        }
        if (got) continue;
        InterlockedExchange(&me->sleep, 1);
        if (__atomic_load_n(&s_p1_gpc.claim, __ATOMIC_SEQ_CST) < __atomic_load_n(&s_p1_gpc.posted, __ATOMIC_SEQ_CST)) {
            InterlockedExchange(&me->sleep, 0);   /* (an event A set meanwhile only makes the next wait return at once) */
            continue;
        }
        WaitForSingleObject(s_p1_gpc.ev[w], 100);
        InterlockedExchange(&me->sleep, 0);
        me->sleeps++;
    }
    return 0;
}
static KAFFINITY p1_busy_lps(int* n_pinned);
/* The workers' cores (P1_GPC_PIN=1): free physical cores -- not A's, not a recorder's affinity when that is a plan,
 * not one a pinned thread of the process uses -- A's L3 first; too few: any LP but A's core. On A, once. */
static void p1_gpc_plan(void)
{
    DWORD_PTR pm = 0, sm = 0;
    for (int w = 0; w < P1_GPC_MAX; w++) s_p1_gpc.mask[w] = 0;
    if (!s_p1_gpc.pin || !GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm) || !pm) return;
    int npin = 0;
    KAFFINITY busy = p1_busy_lps(&npin) | s_p1_cfg.a_core;
    for (int r = 0; r < P1_KMAX; r++)
        if (s_p1_cfg.r_mask[r] && __builtin_popcountll((unsigned long long)s_p1_cfg.r_mask[r]) <= 2) busy |= s_p1_cfg.r_mask[r];
    KAFFINITY core[64], l3a = 0, taken = 0;
    int nc = 0;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationAll, NULL, &len);
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* buf = len ? (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)malloc(len) : NULL;
    if (buf && GetLogicalProcessorInformationEx(RelationAll, buf, &len)) {
        for (DWORD at = 0; at < len;) {
            const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* e = (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)((const u8*)buf + at);
            if (!e->Size) break;
            if (e->Relationship == RelationProcessorCore && e->Processor.GroupMask[0].Group == 0 && nc < 64) {
                const KAFFINITY m = e->Processor.GroupMask[0].Mask & (KAFFINITY)pm;
                if (m) core[nc++] = m;
            } else if (e->Relationship == RelationCache && e->Cache.Level == 3 && e->Cache.GroupMask.Group == 0 &&
                       (e->Cache.GroupMask.Mask & s_p1_cfg.a_core))
                l3a = e->Cache.GroupMask.Mask;
            at += e->Size;
        }
    }
    free(buf);
    int w = 0;
    for (int pass = 0; pass < 2; pass++)
        for (int c = 0; c < nc && w < s_p1_gpc.n; c++) {
            const KAFFINITY m = core[c];
            if ((m & (busy | taken)) || (pass == 0) != ((m & l3a) != 0)) continue;
            s_p1_gpc.mask[w++] = m;
            taken |= m;
        }
    const int free_cores = w;
    for (; w < s_p1_gpc.n; w++) {
        const KAFFINITY m = (KAFFINITY)pm & ~s_p1_cfg.a_core;
        s_p1_gpc.mask[w] = m;
    }
    fprintf(stderr, "[p1gpc] pin plan: %d pinned threads, busy LPs 0x%llX, A's L3 0x%llX, %d free core(s) for %d worker(s)%s%c",
            npin, (unsigned long long)busy, (unsigned long long)l3a, free_cores, s_p1_gpc.n,
            free_cores < s_p1_gpc.n ? " (FALLBACK for the rest: every LP but A's core)" : "", 10);
}
/* At P1's first start, after the GPU ring exists (A; the recorder is idle). Failing: one line, A copies as gpdirect. */
static void p1_gpc_create(void)
{
    if (!s_p1_gpc.n || s_p1_gpc.started) return;
    s_p1_gpc.started = 1;
    s_p1_gpc.q = (p1_gpc_job*)_aligned_malloc(P1_GPC_QN * sizeof(p1_gpc_job), 64);
    if (!s_p1_gpc.q) { fprintf(stderr, "[p1gpc] off: no job ring%c", 10); return; }
    memset(s_p1_gpc.q, 0, P1_GPC_QN * sizeof(p1_gpc_job));
    s_p1_gpc.a_posted = s_p1_gpc.a_fenced = 0;
    s_p1_gpc.posted = s_p1_gpc.claim = s_p1_gpc.done_n = 0;
    s_p1_gpc.r_wm = 0;
    p1_gpc_plan();
    int made = 0;
    for (int w = 0; w < s_p1_gpc.n; w++) {
        s_p1_gpc.ev[w] = CreateEventA(NULL, FALSE, FALSE, NULL);
        DWORD tid = 0;
        s_p1_gpc.th[w] = s_p1_gpc.ev[w] ? CreateThread(NULL, 256u << 10, p1_gpc_main, (void*)(intptr_t)w, 0, &tid) : NULL;
        if (!s_p1_gpc.th[w]) break;
        made++;
    }
    if (made < s_p1_gpc.n) {   /* (the ones made sleep for good: nothing is ever posted) */
        fprintf(stderr, "[p1gpc] off: %d of %d worker threads made (A copies as gpdirect)%c", made, s_p1_gpc.n, 10);
        return;
    }
    __atomic_store_n(&g_p1_gpc_on, 1, __ATOMIC_SEQ_CST);
    fprintf(stderr, "[p1gpc] on: %d copy workers (spin %d us, pieces of %d KB, groups under %d bytes and constants by A), "
                    "pin %s, stores %s%c", s_p1_gpc.n, s_p1_gpc.spin_us, s_p1_gpc.split >> 10, s_p1_gpc.min,
            s_p1_gpc.pin ? "plan" : "off", s_p1_gpc.nt ? "non-temporal (P1_GPNT=1)" : "memcpy", 10);
}
/* A: job t's slot is free once job t - QN is done (counted, A runs jobs meanwhile). */
static void p1_gpc_slot(u64 t)
{
    if (t < P1_GPC_QN) return;
    p1_gpc_job* j = &s_p1_gpc.q[t & (P1_GPC_QN - 1u)];
    if (__atomic_load_n(&j->done, __ATOMIC_ACQUIRE) >= t - P1_GPC_QN + 1u) return;
    const LONGLONG t0 = p1_tsc();
    __atomic_store_n(&s_p1_gpc.posted, s_p1_gpc.a_posted, __ATOMIC_RELEASE);   /* what is written so far may be taken */
    while (__atomic_load_n(&j->done, __ATOMIC_ACQUIRE) < t - P1_GPC_QN + 1u) {
        u64 k;
        if (p1_gpc_take(&k)) { p1_gpc_run(k); s_p1_cn[P1C_A_HELP]++; }
        else _mm_pause();
    }
    s_p1_cn[P1C_QFULL_T] += p1_tsc() - t0; s_p1_cn[P1C_QFULL_N]++;
}
static void p1_gpc_job_put(u8* dst, const u8* src, u32 len, u32 zeros)
{
    const u64 t = s_p1_gpc.a_posted;
    p1_gpc_slot(t);
    p1_gpc_job* j = &s_p1_gpc.q[t & (P1_GPC_QN - 1u)];
    j->dst = dst; j->src = src; j->len = len; j->zeros = zeros;
    s_p1_gpc.a_posted = t + 1u;
    s_p1_cn[P1C_JOBS]++; s_p1_cn[P1C_BYTES] += len;
}
/* A: the pulled image of the draw in A's context into the GPU ring at dst, as p1_a_gp_image lays it out: the groups
 * as jobs (big ones in pieces ending on 64-byte ring addresses; small ones and the constants written by A now).
 * Returns the ticket after its last job (the record's gpc_end). */
static u64 p1_gpc_post_image(u8* dst)
{
    u32 posted = 0;
    for (u32 i = 0; i < dc.gp_n_grp; i++) {
        u8* d = dst + dc.gp_dst[i];
        const u8* s = dc.gp_src[i];
        u32 n = dc.gp_bytes[i];
        if (n < (u32)s_p1_gpc.min) {
            p1_gp_put(d, s, n, 32u);
            if (s_p1_gpc.nt) s_p1_gpc.a_nt_dirty = 1;
            s_p1_cn[P1C_A_SMALL] += n;
            continue;
        }
        while (n) {
            u32 take = n;
            if (n > (u32)s_p1_gpc.split) {
                const u8* cut = (const u8*)((uintptr_t)(d + s_p1_gpc.split) & ~(uintptr_t)63u);
                take = (u32)(cut - d);
            }
            p1_gpc_job_put(d, s, take, take == n ? 32u : 0u);
            d += take; s += take; n -= take;
            posted++;
        }
    }
    if (dc.gp_n_const) {   /* A's own draw context (the next draw rewrites it): written now */
        p1_gp_put(dst + dc.gp_const_at, (const u8*)dc.gp_const, 16u * dc.gp_n_const, 32u);
        if (s_p1_gpc.nt) s_p1_gpc.a_nt_dirty = 1;
    }
    s_p1_cn[P1C_IMG]++;
    if (posted) {
        __atomic_store_n(&s_p1_gpc.posted, s_p1_gpc.a_posted, __ATOMIC_SEQ_CST);
        for (int w = 0; w < s_p1_gpc.n && posted; w++) {
            p1_gpc_w* x = &s_p1_gpw[w];
            if (__atomic_load_n(&x->sleep, __ATOMIC_SEQ_CST) && InterlockedExchange(&x->sleep, 0)) {
                SetEvent(s_p1_gpc.ev[w]);
                s_p1_cn[P1C_WAKES]++;
                posted--;
            }
        }
    }
    return s_p1_gpc.a_posted;
}
/* A's copy fence (EXACTNESS 1): every posted job done before the guest-visible step that follows. Free when nothing
 * was posted since the last one. A runs pending jobs itself while it waits. Counted / timed by reason. */
static void p1_gpc_fence(int why)
{
    if (s_p1_gpc.a_posted == s_p1_gpc.a_fenced) return;
    if ((unsigned)why >= P1GC_NWHY) why = P1GC_JOIN;
    u64 d = __atomic_load_n(&s_p1_gpc.done_n, __ATOMIC_ACQUIRE);
    if (d == s_p1_gpc.a_posted) s_p1_cn[P1C_FREE]++;
    else {
        const LONGLONG t0 = p1_tsc();
        const long long out = (long long)(s_p1_gpc.a_posted - d);
        if (out > s_p1_gpc.max_out) s_p1_gpc.max_out = out;
        while (d != s_p1_gpc.a_posted) {
            u64 t;
            if (p1_gpc_take(&t)) { p1_gpc_run(t); s_p1_cn[P1C_A_HELP]++; }
            else _mm_pause();
            d = __atomic_load_n(&s_p1_gpc.done_n, __ATOMIC_ACQUIRE);
        }
        s_p1_cn[P1C_SYNC_T + why] += p1_tsc() - t0;
        s_p1_cn[P1C_SYNC_N + why]++;
    }
    s_p1_gpc.a_fenced = s_p1_gpc.a_posted;
}
/* cellGcmSys.c (GCM_GPC_FENCE): the walker's guest-visible steps, tagged. */
void rsx_live_draw_p1_gpc_fence(int why)
{
    if (!g_ld_p1_on || t_p1_role != P1_ROLE_A) return;
    p1_gpc_fence(why);
}
/* The recorder (EXACTNESS 2): every job before `end` done, before the draw that needs them is recorded. The done mark
 * moves over the slots in order (a slot's done only rises), so out-of-order completions are never mistaken. */
static void p1_gpc_r_wait(u64 end)
{
    u64 wm = s_p1_gpc.r_wm;
    while (wm < end && __atomic_load_n(&s_p1_gpc.q[wm & (P1_GPC_QN - 1u)].done, __ATOMIC_ACQUIRE) >= wm + 1u) wm++;
    if (wm < end) {
        const LONGLONG t0 = p1_tsc();
        while (wm < end) {
            if (__atomic_load_n(&s_p1_gpc.q[wm & (P1_GPC_QN - 1u)].done, __ATOMIC_ACQUIRE) >= wm + 1u) { wm++; continue; }
            u64 t;
            if (p1_gpc_take(&t)) { p1_gpc_run(t); s_p1_cn[P1C_R_HELP]++; }
            else _mm_pause();
        }
        s_p1_cn[P1C_R_WAIT_T] += p1_tsc() - t0; s_p1_cn[P1C_R_WAIT_N]++;
    }
    s_p1_gpc.r_wm = wm;
}

/* ------------------------------------------------- A: chunks (p1k2, 3c / 3d) */

/* A's register snapshot at the open chunk's start: regs[] and vp[] (what A keeps; the constants are the recorder's),
 * the BEGIN/END state. The recorder compares it with its own registers when it reaches it (p1_r_snap). Bulk (not log
 * KB). */
#define P1_SNAP_HEAD 32u
#define P1_SNAP_BYTES ((u32)P1_A16(P1_SNAP_HEAD + sizeof(((rsx_dispatch*)0)->regs) + sizeof(((rsx_dispatch*)0)->vp)))
static void p1_a_snap(u64 n)
{
    const LONGLONG t0 = p1_tsc();
    u8* p = p1_reserve(P1_SNAP_BYTES);
    u32* hd = (u32*)(p + 16);
    hd[0] = (u32)n; hd[1] = (u32)s_p1_rsx.in_begin_end; hd[2] = s_p1_rsx.current_primitive; hd[3] = 0;
    memcpy(p + P1_SNAP_HEAD, s_p1_rsx.regs, sizeof s_p1_rsx.regs);
    memcpy(p + P1_SNAP_HEAD + sizeof s_p1_rsx.regs, s_p1_rsx.vp, sizeof s_p1_rsx.vp);
    p1_commit(p, P1_OP_SNAP, P1_SNAP_BYTES);
    s_p1_ring.pub_bulk += P1_SNAP_BYTES;
    s_p1_n[P1S_SNAPS]++;
    s_p1_n[P1S_T_SNAP] += p1_tsc() - t0;
}
/* Open chunk `head` at the write position (after room in the table: at most P1_CK_N - 2 chunks not yet translated). */
static void p1_a_ck_open(void)
{
    p1_mb_close();
    if (s_p1_cks.head - __atomic_load_n(&s_p1_cks.baton, __ATOMIC_ACQUIRE) >= P1_CK_N - 2u) {
        const LONGLONG t0 = p1_tsc();
        P1_A_WAIT_UNTIL(s_p1_cks.head - __atomic_load_n(&s_p1_cks.baton, __ATOMIC_ACQUIRE) < P1_CK_N - 2u);
        s_p1_n[P1S_W_CK_T] += p1_tsc() - t0;
        s_p1_n[P1S_W_CK_N]++;
    }
    const u64 n = s_p1_cks.head;
    p1_ck_t* c = &s_p1_ck[n % P1_CK_N];
    c->start = s_p1_ring.w; c->end = 0; c->t_cut = 0; c->why = 0;
    __atomic_store_n(&c->closed, 0, __ATOMIC_SEQ_CST);
    s_p1_cks.w0 = s_p1_ring.w;
    s_p1_cks.draws = 0; s_p1_cks.bulk = 0;
    s_p1_cks.open = 1;
    __atomic_store_n(&s_p1_cks.head, n + 1u, __ATOMIC_SEQ_CST);
    if (s_p1_cfg.snap) p1_a_snap(n);
    s_p1_cks.w_snap = s_p1_ring.w;
    s_p1_n[P1S_CK_OPEN]++;
    p1_r_wake((int)(n % (u64)s_p1_cfg.k));
}
/* Close the open chunk at the write position (published by the caller). */
static void p1_a_ck_close(int why)
{
    if (!s_p1_cks.open) return;
    p1_mb_close();
    p1_ck_t* c = &s_p1_ck[(s_p1_cks.head - 1u) % P1_CK_N];
    c->end = s_p1_ring.w; c->t_cut = p1_tsc(); c->why = why;
    /* P1_GPNT (review): `closed` hands the chunk's records over without p1_publish: A's streaming stores first */
    if (__builtin_expect(s_p1_gpc.a_nt_dirty, 0)) { _mm_sfence(); s_p1_gpc.a_nt_dirty = 0; }
    __atomic_store_n(&c->closed, 1, __ATOMIC_SEQ_CST);
    s_p1_cks.open = 0;
    s_p1_n[P1S_CK_CUT + (why & 7)]++;
}
/* A chunk boundary: P1_CHUNK draws / P1_CHUNK_KB of log, a flip. Never inside BEGIN/END (then only a publish, counted);
 * a chunk holding nothing but its snapshot stays open. */
static void p1_a_cut(int why)
{
    p1_mb_close();
    if (!s_p1_cfg.ck || !s_p1_cks.open) { p1_publish(why); return; }
    if (s_p1_rsx.in_begin_end) { s_p1_n[P1S_CK_DEFER]++; p1_publish(why); return; }
    if (s_p1_ring.w == s_p1_cks.w_snap) { s_p1_n[P1S_CK_EMPTY]++; p1_publish(why); return; }
    p1_a_ck_close(why);
    p1_publish(why);
    p1_a_ck_open();
}
/* Every chunk translated and submitted (P1 stop): the open one is closed, A waits for the baton to pass it. */
static void p1_a_ck_finish(void)
{
    p1_mb_close();
    if (s_p1_cks.open) p1_a_ck_close(P1_PUB_STOP);
    p1_publish(P1_PUB_STOP);
    p1_r_wake_all();
    if (__atomic_load_n(&s_p1_cks.baton, __ATOMIC_ACQUIRE) != s_p1_cks.head) {
        const LONGLONG t0 = p1_tsc();
        P1_A_WAIT_UNTIL(__atomic_load_n(&s_p1_cks.baton, __ATOMIC_ACQUIRE) == s_p1_cks.head);
        s_p1_n[P1S_W_STOP_T] += p1_tsc() - t0;
        s_p1_n[P1S_W_STOP_N]++;
    }
    s_p1_ring.rel_seen = __atomic_load_n(&s_p1_ring.rel, __ATOMIC_ACQUIRE);
}

/* ---------------------------------------------- TL globals (p1k2, 3a P1_TLS) */

typedef struct { void (*bind)(int); void* (*inst)(int); size_t size; } p1_tl_ent;
static rsx_dsp_ep s_p1_ep[P1_KMAX];   /* rsx_dispatch.c's epochs, per recorder */
static void p1_tl_bind_ep(int k) { t_rsx_dsp_ep = k < 0 ? &g_rsx_dsp_ep_main : &s_p1_ep[k]; }
static void* p1_tl_inst_ep(int k) { return k < 0 ? (void*)&g_rsx_dsp_ep_main : (void*)&s_p1_ep[k]; }
#define P1_TL_ENT(name) { p1_tl_bind_##name, p1_tl_inst_##name, sizeof(name##_main) }
static const p1_tl_ent s_p1_tl[] = {
    { p1_tl_bind_ep, p1_tl_inst_ep, sizeof(rsx_dsp_ep) },
    P1_TL_ENT(g_ld_rec), P1_TL_ENT(s_vlm), P1_TL_ENT(s_pso_same), P1_TL_ENT(s_psc), P1_TL_ENT(s_reuse), P1_TL_ENT(s_rv),
};
#define P1_TL_N ((int)(sizeof s_p1_tl / sizeof s_p1_tl[0]))
static void p1_tl_bind_all(int k) { for (int i = 0; i < P1_TL_N; i++) s_p1_tl[i].bind(k); }
/* The translation's values move to copy `to` (-1: the main copies) from whoever holds them. Only while nobody else
 * translates: P1 start / stop (the recorders idle) or the baton (K=2). */
static void p1_tl_move(int to)
{
    if (!s_p1_cfg.tls || s_p1_cks.holder == to) return;
    for (int i = 0; i < P1_TL_N; i++) memcpy(s_p1_tl[i].inst(to), s_p1_tl[i].inst(s_p1_cks.holder), s_p1_tl[i].size);
    s_p1_cks.holder = to;
    s_p1_n[P1S_TL_HAND]++;
}
/* P1_VERIFY: the register file and program memory, before each END word, on both sides. */
static u64 p1_regs_hash(const rsx_dispatch* r)
{
    u64 h = 0x9E3779B97F4A7C15ull;
    const u64* q = (const u64*)r->regs;
    for (u32 i = 0; i < RSX_DSP_NUM_REGS / 2u; i++) h = (h ^ q[i]) * 0x100000001B3ull;
    q = (const u64*)r->vp;
    for (u32 i = 0; i < RSX_DSP_VP_WORDS / 2u; i++) h = (h ^ q[i]) * 0x100000001B3ull;
    return h;
}

/* -------------------------------------------------------- A: raw registers */

static void p1_vtx_set(rsx_dispatch* R, u32 attr, u32 c, float v)   /* vtx_const_set without its counters */
{
    u32 w; memcpy(&w, &v, 4);
    R->regs[(0x1C00u + attr * 0x10u + c * 4u) >> 2] = w;
}
static void p1_vtx_fold(rsx_dispatch* R, u32 m, u32 arg)   /* rsx_dispatch.c vtx_const_fold, the same values */
{
    float f;
    u32 attr, word;
    if (m >= 0x1E40 && m < 0x1E80) {
        attr = (m - 0x1E40) >> 2; memcpy(&f, &arg, 4);
        p1_vtx_set(R, attr, 0, f); p1_vtx_set(R, attr, 1, 0.0f); p1_vtx_set(R, attr, 2, 0.0f); p1_vtx_set(R, attr, 3, 1.0f);
    } else if (m >= 0x1880 && m < 0x1900) {
        attr = (m - 0x1880) >> 3; word = ((m - 0x1880) >> 2) & 1; memcpy(&f, &arg, 4);
        p1_vtx_set(R, attr, word, f);
        if (word == 0) { p1_vtx_set(R, attr, 2, 0.0f); p1_vtx_set(R, attr, 3, 1.0f); }
    } else if (m >= 0x1500 && m < 0x1600) {
        attr = (m - 0x1500) >> 4; word = ((m - 0x1500) >> 2) & 3; memcpy(&f, &arg, 4);
        if (word < 3) p1_vtx_set(R, attr, word, f);
        if (word == 0) p1_vtx_set(R, attr, 3, 1.0f);
    } else if (m >= 0x1900 && m < 0x1940) {
        attr = (m - 0x1900) >> 2;
        p1_vtx_set(R, attr, 0, (float)(int16_t)(arg & 0xFFFF)); p1_vtx_set(R, attr, 1, (float)(int16_t)(arg >> 16));
        p1_vtx_set(R, attr, 2, 0.0f); p1_vtx_set(R, attr, 3, 1.0f);
    } else if (m >= 0x1940 && m < 0x1980) {
        attr = (m - 0x1940) >> 2;
        for (u32 c = 0; c < 4; c++) p1_vtx_set(R, attr, c, (float)((arg >> (8 * c)) & 0xFF) / 255.0f);
    } else if ((m >= 0x1980 && m < 0x1A00) || (m >= 0x0A80 && m < 0x0B00)) {
        const u32 base = m >= 0x1980 ? 0x1980u : 0x0A80u;
        const float k = m >= 0x1980 ? 1.0f : 1.0f / 32767.0f;
        attr = (m - base) >> 3; word = ((m - base) >> 2) & 1;
        p1_vtx_set(R, attr, word * 2 + 0, (float)(int16_t)(arg & 0xFFFF) * k);
        p1_vtx_set(R, attr, word * 2 + 1, (float)(int16_t)(arg >> 16) * k);
    }
}
static void p1_a_end(u32 method, u32 arg);
/* One word on A's register copy: what rsx_dispatch_method stores, and the sinks A needs (begin, batches). */
static void p1_a_apply(u32 method, u32 arg)
{
    method &= 0xFFFFCu;
    const u32 idx = method >> 2;
    if (idx >= RSX_DSP_NUM_REGS) return;
    rsx_dispatch* R = &s_p1_rsx;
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
    case 3:   /* BEGIN (END: p1_a_end, before this) */
        if (arg) { R->in_begin_end = 1; R->current_primitive = arg; R->inline_len = 0; dc_reset(); s_p1_wa.live = 0; }
        break;
    case 4:
        if (g_ld_movie_mode) { s_acw.movie_seen = 1; break; }   /* as sink_draw_arrays (ACUT S3: A captures this END itself) */
        dc.n_packets++;
        if (dc.n_arr >= LD_DC_BATCHES) break;
        dc.arr[dc.n_arr].first = arg & 0xFFFFFFu; dc.arr[dc.n_arr].count = (arg >> 24) + 1u; dc.n_arr++;
        break;
    case 5:
        if (g_ld_movie_mode) { s_acw.movie_seen = 1; break; }   /* as sink_draw_index (ACUT S3: as above) */
        dc.n_packets++;
        if (dc.n_idx >= LD_DC_BATCHES) break;
        dc.idx[dc.n_idx].first = arg & 0xFFFFFFu; dc.idx[dc.n_idx].count = (arg >> 24) + 1u; dc.n_idx++;
        break;
    case 6:   /* p1fix: A keeps the stream too (rsx_dispatch.c M_INLINE_ARRAY, the same bytes and cap) */
        if (R->inline_len + 4u <= RSX_DSP_INLINE_MAX_BYTES) {
            u8* q = R->inline_data + R->inline_len;
            q[0] = (u8)(arg >> 24); q[1] = (u8)(arg >> 16); q[2] = (u8)(arg >> 8); q[3] = (u8)arg;
            R->inline_len += 4u;
        } else if (R->inline_len) { R->inline_len = 0; R->inline_dropped++; }
        break;
    default: break;
    }
}

/* One word from the walker (rsx_live_draw_method on A). */
static void p1_a_flipw(u32 method, u32 arg);
static void p1_a_word(u32 method, u32 arg)
{
    if (!g.ready) return;   /* as ld_method_full */
    if (g_ld_movie_mode) {
        if (g_ld_movie_track_rsx < 0) g_ld_movie_track_rsx = getenv("RSX_MOVIE_TRACK") ? 1 : 0;
        if (!g_ld_movie_track_rsx) return;
    }
    const u32 m = method & 0xFFFFCu;   /* (p1fix: single words are counted per batch, p1_mb_close) */
    if (m == 0xE920u || m == 0xE924u || m == 0xE944u) { s_p1_n[P1S_WORDS]++; p1_a_flipw(method, arg); return; }
    if (m == 0x1808u && !arg) { s_p1_n[P1S_WORDS]++; p1_a_end(method, arg); return; }
    u32* p = p1_mb_room(1);
    p[0] = method; p[1] = arg;
    p1_a_apply(method, arg);
}

/* A whole FIFO packet from cellGcmSys.c's batch path (subchannel 0, one IO page, no walker specials). 1: taken (A's
 * copy has it, the log has it as one entry); 0: the walker hands the words over one by one as before. Packets that
 * hold a BEGIN_END or flip word go word by word (an END is its own DRAW record). */
int rsx_live_draw_p1_packet(u32 type, u32 method, u32 count, u32 dea0)
{
    extern uint8_t* vm_base;
    if (t_p1_role != P1_ROLE_A || !g_ld_p1_on || !g.ready || g_ld_movie_mode) return 0;
    if (!count || count > P1_PK_MAX || method > 0xFFFCu) return 0;
    const u32 step = type == 0 ? 4u : 0u;
    const u32 m0 = method & 0xFFFCu, m1 = m0 + (count - 1u) * step;
    if (m0 <= 0x1808u && 0x1808u <= m1) return 0;
    if (m1 >= 0xE920u && m0 <= 0xE944u) return 0;
    /* p1fix: timed on one packet in P1_SPLIT, scaled (two rdtsc per packet were most of what p1s2 measured) */
    const u32 sp = (u32)s_p1_cfg.split;
    const int timed = sp && (sp == 1u || (++s_p1_wa.pk_n % sp) == 0u);
    const LONGLONG t0 = timed ? p1_tsc() : 0;
    const u8* be = vm_base + dea0;
    const u32 cls = s_p1_pk_small ? 0u :   /* ACUT_SMALLPK: class 0 (the recorder replays it word by word, as the pairs) */
        m0 == 0x0100u ? 1u : (m0 >= 0x1EFCu && m0 < 0x1F80u) ? 2u : (m0 >= 0x0B80u && m0 < 0x0C00u) ? 3u : 0u;
    u32* p = p1_mb_room(1u + (count + 1u) / 2u);
    s_p1_wa.mb_pk_pairs += 1u + (count + 1u) / 2u;
    p[0] = 0x80000000u | (cls << 28) | ((type & 3u) << 26) | m0;
    p[1] = count;
    u32* d = p + 2;
    u32 m = m0;
    for (u32 i = 0; i < count; i++, m += step) {
        const u32 a = ((u32)be[i * 4u] << 24) | ((u32)be[i * 4u + 1u] << 16) | ((u32)be[i * 4u + 2u] << 8) | be[i * 4u + 3u];
        d[i] = a;
        p1_a_apply(m, a);
    }
    s_p1_n[P1S_PK]++; s_p1_n[P1S_PK_WORDS] += count; s_p1_n[P1S_WORDS] += count;
    if (timed) s_p1_n[P1S_T_PK] += (p1_tsc() - t0) * (LONGLONG)sp;
    return 1;
}
/* ACUT S1 L2 (ACUT_SMALLPK, cellGcmSys.c): a 1-3 word packet of ordinary words (the same gates as the batch path) as one
 * log entry of class 0. The recorder's p1_r_packet then calls rsx_live_draw_method per word, method and argument as
 * the pairs gave them, in order; A's register copy gets the same words through p1_a_apply in the same order. */
int rsx_live_draw_p1_small(u32 type, u32 method, u32 count, u32 dea0)
{
    s_p1_pk_small = 1;
    const int r = rsx_live_draw_p1_packet(type, method, count, dea0);
    s_p1_pk_small = 0;
    return r;
}

/* ------------------------------------------------------------ A: capture */

static int p1_a_nowrite(const rsx_dispatch* r)   /* sink_end_impl's LD_SKIP_NOWRITE test (OCCL is off with P1) */
{
    static int s_skip = -1;
    if (s_skip < 0) { const char* e = getenv("LD_SKIP_NOWRITE"); s_skip = !(e && e[0] == '0'); }
    if (!s_skip) return 0;
    const u32 targets = rsx_dsp_reg(r, 0x0220u) & 0x1Fu;
    const int color = (rsx_dsp_reg(r, M_COLOR_MASK) != 0u && targets != 0u) || (targets > 1u && rsx_dsp_reg(r, 0x0370u) != 0u);
    const int depth = (rsx_dsp_reg(r, M_DEPTH_TEST_ENABLE) & 1u) && (rsx_dsp_reg(r, M_DEPTH_WRITE) & 1u);
    const int stencil = (rsx_dsp_reg(r, M_STENCIL_TEST_ENABLE) & 1u) &&
                        ((rsx_dsp_reg(r, M_STENCIL_MASK) & 0xFFu) ||
                         ((rsx_dsp_reg(r, M_TWO_SIDED_STENCIL) & 1u) && (rsx_dsp_reg(r, 0x0354u) & 0xFFu)));
    return !color && !depth && !stencil;
}
/* ld_current_vertex_layout's plan from A's vp[] (its own memo: the serial memos are the recorder's). ACUT S3: the memo
 * table is the caller's (A: s_p1_vpm; a capture worker: its own). */
static void p1_a_layout(p1_vpm_t* tab, const rsx_dispatch* r, rsx_vertex_layout_plan* out)
{
    memset(out, 0, sizeof *out);
    t_ld_vel = 1;
    const u32 start = rsx_dsp_vp_start(r);
    if (start >= RSX_DSP_VP_INSTR) { rsx_vertex_layout_plan_init(out, 0xFFFFu); return; }
    const u8* vp_uc = (const u8*)(r->vp + start * 4);
    const u32 instrs = rsx_vp_program_size_instrs(vp_uc, (RSX_DSP_VP_INSTR - start) * 16);
    u32 mask = 0xFFFFu;
    if (!instrs) { rsx_vertex_layout_plan_init(out, mask); return; }
    const u32 bytes = instrs * 16u;
    u32 w0, w1, w2;
    memcpy(&w0, vp_uc, 4); memcpy(&w1, vp_uc + ((bytes / 2u) & ~3u), 4); memcpy(&w2, vp_uc + bytes - 4u, 4);
    u32 h = (start * 31u + instrs) * 0x9E3779B1u ^ w0 ^ (w1 * 0x85EBCA6Bu) ^ (w2 * 0xC2B2AE35u);
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
    p1_vpm_t* e = &tab[h & (P1_VPM_N - 1u)];
    if (e->ok && e->instrs == instrs && e->start == start && memcmp(e->bytes, vp_uc, bytes) == 0) { *out = e->plan; t_ld_vel = e->vel; return; }
    ld_vp_input_mask(vp_uc, instrs, &mask);
    rsx_vertex_layout_plan_init(out, mask & 0xFFFFu);
    if (bytes > e->cap) {
        u8* nb = (u8*)realloc(e->bytes, bytes);
        if (!nb) { e->ok = 0; return; }
        e->bytes = nb; e->cap = bytes;
    }
    memcpy(e->bytes, vp_uc, bytes);
    e->start = start; e->instrs = instrs; e->plan = *out; e->ok = 1;
    e->vel = t_ld_vel = ld_vel_program(vp_uc, instrs);
}
/* The fragment program: unchanged bytes in A's slot (compared every draw), or new ones to send. */
static const u8* p1_a_fp(const rsx_dispatch* r, p1_draw* d)
{
    u32 loc = 0;
    const u32 off = rsx_dsp_fragment_program(r, &loc);
    d->fp_loc = loc; d->fp_off = off; d->fp_kind = P1_FP_NULL;
    const u8* p = guest_ptr(loc, off, 16);
    if (!p) return NULL;
    const u32 si = p1_fp_slot_of(loc, off);
    p1_fp_slot* s = &s_p1_afp[si];
    d->fp_slot = si;
    if (s->valid && s->loc == loc && s->off == off) {
        const u8* q = guest_ptr(loc, off, s->size);
        if (q && memcmp(q, s->bytes, s->size) == 0) { d->fp_kind = P1_FP_OK; d->fp_size = s->size; return NULL; }
    }
    const u32 size = rsx_fp_program_size(p, 0x10000);
    const u8* q = size ? guest_ptr(loc, off, size) : NULL;
    if (!q) return NULL;   /* no end in 64 KB, or not all mapped: get_pso_full gives up on it too */
    if (size > s->cap) {
        u8* nb = (u8*)realloc(s->bytes, size);
        if (!nb) { s->valid = 0; return NULL; }
        s->bytes = nb; s->cap = size;
    }
    memcpy(s->bytes, q, size);
    s->loc = loc; s->off = off; s->size = size; s->valid = 1;
    d->fp_kind = P1_FP_OK; d->fp_size = size; d->fp_new = 1;
    return s->bytes;
}
/* texture_srv_slot's refresh rules for one bind, on A's tracker. 1: the bytes go into the record. */
static int p1_a_tex(const rsx_dsp_texture* t, p1_cap* c)
{
    static int refresh = -1, intra = -1, audit = -1, every = -1;
    if (refresh < 0) {
        refresh = getenv("RSX_NO_TEX_REFRESH") ? 0 : 1;
        const char* e = getenv("LD_TEX_INTRAFRAME"); intra = !(e && e[0] == '0');
        e = getenv("LD_TEX_AUDIT"); audit = e ? atoi(e) : 240; if (audit < 0) audit = 0;
        e = getenv("LD_TEX_WW_EVERY"); every = e ? atoi(e) : 1; if (every < 1) every = 1;
    }
    extern volatile u32 g_gcm_io_remap_gen;
    extern volatile int g_ld_ww_every_on; extern int ld_ww_ab(void);
    const u32 span = texture_source_span(t);
    c->loc = t->location; c->off = t->offset; c->span = span; c->flags = P1_CAP_TEX; c->o_data = 0; c->pad = 0;
    p1_tct_t* e = p1_tct_get(t->location, t->offset, span);
    s_p1_tct_last = e;   /* ACUT_TEXMEMO */
    const u32 idx = (u32)(e - s_p1_tct);
    const u32 F = s_p1_wa.frame;
    if (!e->used) {
        memset(e, 0, sizeof *e);
        e->used = 1; e->loc = t->location; e->off = t->offset; e->span = span;
        e->io_gen = g_gcm_io_remap_gen;   /* taken before the hash, as the miss path */
        if (ld_dirty_enabled()) {
            (void)ld_dirty_sync(span ? guest_ptr(t->location, t->offset, span) : NULL, span);
            e->dirty_gen = s_dirty_gen;
        }
        int rd = 0;
        e->hash = texture_content_hash(t, &rd);
        e->readable = (u8)rd;
        e->hashed_frame = F;
    } else if (refresh) {
        if (t->location == 1u && e->io_gen != g_gcm_io_remap_gen) {
            e->io_gen = g_gcm_io_remap_gen; e->dirty_gen = 0; e->hashed_frame = F - 1u;
        }
        if (intra && e->hashed_frame == F && e->dynamic_frame && F - e->dynamic_frame <= 2u && e->dirty_gen && ld_dirty_enabled()) {
            const u32 gnow = ld_dirty_sync(span ? guest_ptr(t->location, t->offset, span) : NULL, span);
            if (gnow != ~0u && gnow > e->dirty_gen) { e->hashed_frame = F - 1u; g_ld_tex_intraframe++; }
        }
        const int audit_due = audit && ((F + idx * 7u) % (u32)audit) == 0u;
        if (every > 1 && (!ld_ww_ab() || g_ld_ww_every_on) && !audit_due && e->hashed_frame != F && e->dirty_gen &&
            ld_dirty_enabled() && (!e->dynamic_frame || F - e->dynamic_frame > 60u) && ((F + idx) % (u32)every) != 0u) {
            e->hashed_frame = F;
            g_ld_tex_hash_skipped++;
        }
        int audit_only = 0;
        if (e->hashed_frame != F && e->dirty_gen && ld_dirty_enabled()) {
            const u32 gnow = ld_dirty_sync(span ? guest_ptr(t->location, t->offset, span) : NULL, span);
            if (gnow <= e->dirty_gen) {
                if (!audit_due) { e->hashed_frame = F; g_ld_tex_hash_skipped++; }
                else audit_only = 1;
            }
        }
        if (e->hashed_frame != F) {
            if (ld_dirty_enabled()) {
                (void)ld_dirty_sync(span ? guest_ptr(t->location, t->offset, span) : NULL, span);
                e->dirty_gen = s_dirty_gen;
            }
            g_ld_tex_hash_done++;
            int rd = 0;
            const u64 hash = texture_content_hash(t, &rd);
            e->hashed_frame = F;
            if (audit_only) { g_ld_tex_audits++; if (rd && hash != e->hash) g_ld_tex_audit_changed++; }
            if (rd && hash != e->hash) { e->hash = hash; e->dynamic_frame = F ? F : 1u; }
            e->readable = (u8)rd;
        }
    }
    c->hash = e->hash;
    if (e->readable) c->flags |= P1_CAP_READABLE;
    return e->readable && span && (!e->sent_valid || e->sent != e->hash);
}
/* ACUT S1 C2 (ACUT_TEXMEMO=1): a per-unit memo of the last p1_a_tex call. rsx_dsp_get_texture reads exactly the unit's
 * eight words at 0x1A00 + unit * 0x20 and its control3 word (0x1840 + unit * 4), and texture_source_span is a function
 * of that texture alone: equal words = the same texture, the same span, the same tracker entry (the tracker is never
 * cleared in between: s_p1_tct_gen; and p1_tct_get would not clear it now: below 3/4 full). In that state p1_a_tex,
 * for an entry hashed this frame (F) whose intraframe re-check does not apply and whose IO mapping did not change,
 * takes no branch that does anything (no write watch, no hash, no counter): its answer is the entry's hash / readable /
 * sent state, which the memo reads the same way. Any other state: the full call (and the memo is taken again). */
static void p1_a_tex_memo_put(const rsx_dispatch* R, u32 un, const rsx_dsp_texture* t, const p1_cap* c)
{
    p1_tmemo_t* m = &s_p1_tmemo[un];
    const u32 base = (0x1A00u + un * 0x20u) >> 2;
    for (u32 k = 0; k < 8u; k++) m->regs[k] = R->regs[base + k];
    m->regs[8] = R->regs[(0x1840u + un * 4u) >> 2];
    m->t = *t; m->span = c->span; m->e = s_p1_tct_last; m->gen = s_p1_tct_gen; m->valid = 1;
}
static int p1_a_tex_memo_hit(const rsx_dispatch* R, u32 un, rsx_dsp_texture* t, p1_cap* c, int* send)
{
    const p1_tmemo_t* m = &s_p1_tmemo[un];
    if (!m->valid || m->gen != s_p1_tct_gen) return 0;
    const u32 base = (0x1A00u + un * 0x20u) >> 2;
    for (u32 k = 0; k < 8u; k++) if (R->regs[base + k] != m->regs[k]) return 0;
    if (R->regs[(0x1840u + un * 4u) >> 2] != m->regs[8]) return 0;
    const p1_tct_t* e = m->e;
    if (!e || !e->used || e->loc != m->t.location || e->off != m->t.offset || e->span != m->span) return 0;
    if (s_p1_tct_n >= P1_TCT_N / 4u * 3u) return 0;   /* p1_tct_get would clear the tracker */
    if (s_p1_acut.tm_refresh) {
        extern volatile u32 g_gcm_io_remap_gen;
        const u32 F = s_p1_wa.frame;
        if (e->hashed_frame != F) return 0;
        if (m->t.location == 1u && e->io_gen != g_gcm_io_remap_gen) return 0;
        if (s_p1_acut.tm_intra && e->dynamic_frame && F - e->dynamic_frame <= 2u && e->dirty_gen && ld_dirty_enabled()) return 0;
    }
    *t = m->t;
    c->loc = m->t.location; c->off = m->t.offset; c->span = m->span; c->flags = P1_CAP_TEX; c->o_data = 0; c->pad = 0;
    c->hash = e->hash;
    if (e->readable) c->flags |= P1_CAP_READABLE;
    *send = e->readable && m->span && (!e->sent_valid || e->sent != e->hash);
    return 1;
}
static u32 p1_a_vtex_span(const rsx_dsp_vertex_texture* vt)   /* the bytes vertex_texture_hash reads (0: none) */
{
    vertex_texture_format_t format;
    if (!vertex_texture_format(vt, &format) || !vt->width || !vt->height || vt->width > 4096 || vt->height > 4096) return 0;
    const u64 row = (u64)vt->width * format.bytes_per_texel;
    const u64 pitch = vt->pitch ? vt->pitch : row;
    const u64 span = pitch * vt->height;
    if (row > UINT32_MAX || pitch < row || pitch > UINT32_MAX || span > UINT32_MAX) return 0;
    return (u32)span;
}
/* GP_PULL's upload image as gp_upload lays it out (the guest's bytes as A saw them at the END), without its counters. */
static void p1_a_gp_image(u8* dst)
{
    for (u32 i = 0; i < dc.gp_n_grp; i++) {
        memcpy(dst + dc.gp_dst[i], dc.gp_src[i], dc.gp_bytes[i]);
        memset(dst + dc.gp_dst[i] + dc.gp_bytes[i], 0, 32);
    }
    if (dc.gp_n_const) {
        memcpy(dst + dc.gp_const_at, dc.gp_const, 16u * dc.gp_n_const);
        memset(dst + dc.gp_const_at + 16u * dc.gp_n_const, 0, 32);
    }
}

/* p1fix: may A keep this draw's raw spans instead of converting it (fetch_batches_hoisted asks, before the
 * conversion)? Every layout attribute that reads guest bytes must have one contiguous span (stable_base); in an inline
 * plan an attribute outside the stream takes its default and reads nothing. Else A converts it, as p1s2 did. */
static int p1_a_raw_ok(const rsx_vertex_fetch_plan* plan, const rsx_vertex_layout_plan* layout)
{
    if (!s_p1_cfg.raw || !layout->stride || !layout->count) return 0;
    for (u32 s = 0; s < layout->count; s++) {
        const rsx_vertex_fetch_attr* f = &plan->attr[layout->attrs[s]];
        if (!f->desc.type || !f->desc.size) continue;
        if (!f->stable_base) { if (plan->inline_data) continue; return 0; }
        if (f->stable_last < f->stable_first || !f->elem_size) return 0;
    }
    return 1;
}
/* p1fix: a raw draw's spans: each layout attribute's stable_first..stable_last (every byte the conversion reads: the
 * SIMD loops stay inside range * stride + elem_size), overlapping spans merged, each merged span 16-aligned in the
 * record; rv->span_off per slot. 0: a span over 48 MB (the draw goes live, as "too big"). */
typedef struct { const u8* src[RSX_DSP_NUM_VERTEX_ATTR]; u32 len[RSX_DSP_NUM_VERTEX_ATTR]; u32 n; u64 bytes; } p1_segs;
static int p1_a_raw_plan(const rsx_vertex_layout_plan* L, p1_rv* rv, p1_segs* sg)
{
    const rsx_vertex_fetch_plan* fp = &dc.fetch_plan;
    const u8* lo[RSX_DSP_NUM_VERTEX_ATTR]; const u8* hi[RSX_DSP_NUM_VERTEX_ATTR]; u8 who[RSX_DSP_NUM_VERTEX_ATTR];
    u32 n = 0;
    for (u32 s = 0; s < RSX_DSP_NUM_VERTEX_ATTR; s++) rv->span_off[s] = ~0u;
    sg->n = 0; sg->bytes = 0;
    for (u32 s = 0; s < L->count && s < RSX_DSP_NUM_VERTEX_ATTR; s++) {
        const rsx_vertex_fetch_attr* f = &fp->attr[L->attrs[s]];
        if (!f->desc.type || !f->desc.size || !f->stable_base) continue;
        const u64 len = (u64)(f->stable_last - f->stable_first) * f->stride + f->elem_size;
        if (len > (48ull << 20)) return 0;
        const u8* a = f->stable_base;
        u32 k = n++;   /* by address */
        while (k && lo[k - 1] > a) { lo[k] = lo[k - 1]; hi[k] = hi[k - 1]; who[k] = who[k - 1]; k--; }
        lo[k] = a; hi[k] = a + len; who[k] = (u8)s;
    }
    for (u32 i = 0; i < n; ) {
        const u8* a = lo[i]; const u8* e = hi[i];
        const u32 j = i;
        for (i++; i < n && lo[i] <= e; i++) if (hi[i] > e) e = hi[i];
        const u64 len = (u64)(e - a);
        if (len > (48ull << 20)) return 0;
        for (u32 k = j; k < i; k++) rv->span_off[who[k]] = (u32)(sg->bytes + (u64)(lo[k] - a));
        sg->src[sg->n] = a; sg->len[sg->n] = (u32)len; sg->n++;
        sg->bytes += P1_A16(len);
    }
    return 1;
}
/* p1fix: dc.refs is one run (refs[i] = { refs[0].vertex_id + i, refs[0].base_index }): the record keeps refs[0] only. */
static int p1_a_refs_run(void)
{
    const rsx_vertex_ref* r = dc.refs;
    const u32 n = dc.n_refs;
    if (!n || !r) return 0;
    const u32 v0 = r[0].vertex_id, b0 = r[0].base_index;
    for (u32 i = 1; i < n; i++) if (r[i].vertex_id != v0 + i || r[i].base_index != b0) return 0;
    return 1;
}

/* ACUT S2 (cellGcmSys.c gcm_rel_submit; ACUT_FRONT=1): the draw seq n -- A's END count -- a release op follows. A only. */
extern volatile int g_acut_front;
volatile unsigned long long g_acut_draw_n;
volatile int g_acut_w_on;   /* ACUT S3: capture workers run (rsx_acut.inc; cellGcmSys.c's frontier reads it) */

/* ACUT S3: p1_a_end's capture was split into the pieces below so that A (ap == NULL: today's code, statement for
 * statement) and a capture worker (ap = A's DRAWREF: the program / texture part comes from A) run the same lines.
 * A's context is s_p1_cx_a (constant: after inlining its counters are today's direct stores). */
static const p1_cx s_p1_cx_a = { &s_p1_rsx, s_p1_n, s_p1_gn, s_p1_in, &s_p1_wa.dr_n, &s_p1_wa.live, s_p1_vpm, P1_WR_RING, NULL };
/* The END word's own effects on the register copy, and an inline stream becoming one array batch of the context. */
static inline __attribute__((always_inline)) void p1_end_head(rsx_dispatch* R, int* live, int movie)
{
    R->regs[0x1808u >> 2] = 0;
    const u32 inl_len = R->inline_len;
    R->in_begin_end = 0; R->inline_len = 0;
    if (inl_len && !movie) {
        if (s_p1_cfg.inl_live) { *live = 1; dc.n_packets++; }   /* P1_INL_LIVE=1: p1s2 (sink_inline_array's own checks: the recorder's) */
        else {   /* p1fix: sink_inline_array on A's copy of the stream (the recorder's dispatch hands its own copy over) */
            const u32 stride = rsx_vertex_inline_layout(R, dc.inl_off);
            if (stride && inl_len >= stride) {
                dc.inl = R->inline_data; dc.inl_bytes = inl_len; dc.inl_stride = stride;
                dc.n_packets++;
                if (dc.n_arr < LD_DC_BATCHES) { dc.arr[dc.n_arr].first = 0; dc.arr[dc.n_arr].count = inl_len / stride; dc.n_arr++; }
            }
        }
    }
}
/* A's part of a drawable draw: the fragment program (p1_a_fp), each enabled texture's check on A's tracker (p1_a_tex,
 * ACUT_TEXMEMO), the vertex textures. A only (the trackers are A's). */
static inline __attribute__((always_inline)) const u8* p1_a_texfp(rsx_dispatch* R, p1_draw* pd, p1_cap* caps,
                                                                    const u8** cap_src, u8* cap_send, u32* pn_caps,
                                                                    u64* pdata_bytes, int timed, LONGLONG tk, LONGLONG tt)
{
    p1_draw* const dd = pd;
    u32 n_caps = *pn_caps;
    u64 data_bytes = *pdata_bytes;
    const u8* fp_bytes = p1_a_fp(R, dd);
    if (timed) { const LONGLONG tf = p1_tsc(); s_p1_n[P1S_T_FP] += (tf - tt) * tk; tt = tf; }
    for (u32 un = 0; un < RSX_DSP_NUM_TEXTURES; un++) {
        if (!(rsx_dsp_reg(R, 0x1A0Cu + un * 0x20u) >> 31)) continue;
        rsx_dsp_texture t;
        p1_cap* c = &caps[n_caps];
        int tsend = 0;
        if (s_p1_acut.tm && p1_a_tex_memo_hit(R, un, &t, c, &tsend)) {   /* ACUT_TEXMEMO: p1_a_tex's answer, unchanged */
            s_p1_in[P1I_TM_HIT]++;
            if (s_p1_acut.tm_verify) {   /* ACUT_TEXMEMO_VERIFY: the full way too, compared; its answer is used */
                rsx_dsp_texture t2; p1_cap c2;
                memset(&c2, 0, sizeof c2);
                rsx_dsp_get_texture(R, un, &t2);
                const int s2 = p1_a_tex(&t2, &c2);
                s_p1_in[P1I_TM_V_N]++;
                if (s2 != tsend || memcmp(&c2, c, sizeof c2) != 0 || memcmp(&t2, &t, sizeof t) != 0) s_p1_in[P1I_TM_V_BAD]++;
                t = t2; *c = c2; tsend = s2;
                p1_a_tex_memo_put(R, un, &t, c);
            }
        } else {
            rsx_dsp_get_texture(R, un, &t);
            if (!t.enabled) continue;
            tsend = p1_a_tex(&t, c);
            if (s_p1_acut.tm) { s_p1_in[P1I_TM_MISS]++; p1_a_tex_memo_put(R, un, &t, c); }
        }
        cap_src[n_caps] = NULL;
        cap_send[n_caps] = (u8)tsend;
        if (cap_send[n_caps]) {
            const u8* src = guest_ptr(t.location, t.offset, c->span);
            if (src && c->span <= P1_TEX_MAX) { cap_src[n_caps] = src; c->flags |= P1_CAP_DATA; data_bytes += P1_A16(c->span); }
            else { dd->flags |= P1_D_SYNC; if (!dd->why) dd->why = P1_LIVE_TEX; }   /* the recorder reads it while A waits */
        }
        n_caps++;
    }
    for (u32 un = 0; un < RSX_DSP_NUM_VERTEX_TEXTURES; un++) {
        rsx_dsp_vertex_texture vt; rsx_dsp_get_vertex_texture(R, un, &vt);
        if (!vt.enabled) continue;
        const u32 span = p1_a_vtex_span(&vt);
        const u8* src = span ? guest_ptr(vt.location, vt.offset, span) : NULL;
        if (!src) continue;
        p1_cap* c = &caps[n_caps];
        memset(c, 0, sizeof *c);
        cap_send[n_caps] = 0;
        c->loc = vt.location; c->off = vt.offset; c->span = span;
        c->flags = P1_CAP_VTEX | P1_CAP_READABLE;
        if (span <= P1_TEX_MAX) { c->flags |= P1_CAP_DATA; cap_src[n_caps] = src; data_bytes += P1_A16(span); }
        else { cap_src[n_caps] = NULL; dd->flags |= P1_D_SYNC; if (!dd->why) dd->why = P1_LIVE_TEX; }
        n_caps++;
    }
    if (timed) s_p1_n[P1S_T_TEX] += (p1_tsc() - tt) * tk;
    *pn_caps = n_caps;
    *pdata_bytes = data_bytes;
    return fp_bytes;
}
/* ACUT S3, a worker: A's part of the draw from its DRAWREF -- the program fields (and new bytes), the captures with A's
 * sources and send decisions, A's SYNC (LIVE_TEX) -- where the texture loop would have set them. */
static const u8* p1_dref_take(const p1_dref* ap, p1_draw* d, p1_cap* caps, const u8** cap_src, u8* cap_send, u32* pn_caps,
                              u64* pdata_bytes)
{
    d->fp_kind = ap->fp_kind; d->fp_loc = ap->fp_loc; d->fp_off = ap->fp_off; d->fp_size = ap->fp_size;
    d->fp_slot = ap->fp_slot; d->fp_new = ap->fp_new;
    const p1_dcap* dc_ = (const p1_dcap*)((const u8*)ap + ap->o_caps);
    u64 data_bytes = 0;
    for (u32 i = 0; i < ap->n_caps; i++) {
        caps[i] = dc_[i].cap;
        cap_src[i] = dc_[i].src;
        cap_send[i] = (u8)dc_[i].send;
        if (caps[i].flags & P1_CAP_DATA) data_bytes += P1_A16(caps[i].span);
    }
    *pn_caps = ap->n_caps;
    *pdata_bytes = data_bytes;
    if (ap->aflags & ACA_SYNC) { d->flags |= P1_D_SYNC; if (!d->why) d->why = ap->why ? ap->why : P1_LIVE_TEX; }
    return ap->fp_new ? (const u8*)ap + ap->o_fp : NULL;
}
/* The capture of one draw and its record (the END word with it). cx: whose (A: s_p1_cx_a). ap: NULL on A (the program /
 * texture part is made here); a worker passes A's DRAWREF. head_done: the END's effects were applied already (ACUT S3: A
 * decides first whether it captures the draw itself). Returns the record's flags. */
static inline __attribute__((always_inline)) u32 p1_cap_core_i(const p1_cx* cx, u32 method, u32 arg, const p1_dref* ap,
                                                               int head_done)
{
    rsx_dispatch* R = cx->R;
    p1_fx* const fx = t_fx;
    if (cx->wr == P1_WR_RING) p1_mb_close();
    const LONGLONG t0 = p1_tsc();
    /* p1fix: the split timers on one draw in P1_SPLIT, scaled by it (the total, T_CAP, on every draw) */
    const u32 sp = (u32)s_p1_cfg.split;
    const int timed = sp && (sp == 1u || (++*cx->dr_n % sp) == 0u);
    const LONGLONG tk = (LONGLONG)sp;
    p1_draw d;
    memset(&d, 0, sizeof d);
    d.method = method; d.arg = arg;
    fx->ibd_ok = 0;   /* ACUT P1_IBDIRECT: only this draw's fetch may set it */
    if (s_p1_cfg.verify) d.rhash = p1_regs_hash(R);   /* before the END word, as the recorder takes its own */
#define P1_MOVIE (ap ? 0 : g_ld_movie_mode)   /* ACUT S3: a worker's draw: A saw no movie mode at its END */
    if (!head_done) p1_end_head(R, cx->live, P1_MOVIE);
    rsx_vertex_layout_plan layout;
    memset(&layout, 0, sizeof layout);
    int drawable = 0, run = 0;
    p1_rv rv;
    p1_segs sg;
    memset(&rv, 0, sizeof rv);
    sg.n = 0; sg.bytes = 0;
    if (dc.n_packets && !P1_MOVIE && !p1_a_nowrite(R)) {
        d.flags = P1_D_CAPTURED;
        if (*cx->live) { d.flags |= P1_D_LIVE | P1_D_SYNC; d.why = P1_LIVE_INLINE; drawable = 1; }
        else {
            p1_a_layout(cx->vpm, R, &layout);
            dc.vx_pending = 0; dc.wk_vdefer = 0; dc.raw = 0;
            fetch_batches_hoisted(&layout, 1);   /* p1fix: stops before the conversion when p1_a_raw_ok (wk_vdefer 2) */
            if (!dc.n_source_refs) dc.n_source_refs = dc.n_verts;
            if (timed) cx->n[P1S_T_FETCH] += (p1_tsc() - t0) * tk;
            d.fetch_ok = (u32)(dc.fetch_ok != 0);
            d.layout = dc.raw == 2 ? dc.layout : layout;
            if (dc.n_verts && dc.fetch_ok) {
                d.n_verts = dc.n_verts; d.n_refs = dc.n_refs; d.n_source_refs = dc.n_source_refs;
                d.refs_remapped = (u32)(dc.refs_remapped != 0); d.n_cuts = dc.n_cuts;
                int indexed = 0;
                const u32 prim = R->current_primitive;
                if (rsx_vertex_topology_plan(prim, dc.refs_remapped, &indexed)) {
                    const u32 n_tri = indexed ? topology_index_count(prim) : dc.n_source_refs - dc.n_source_refs % 3u;
                    drawable = n_tri != 0;
                }
                if (drawable) {
                    if (dc.raw == 2) { d.flags |= P1_D_GP; d.vbytes = dc.gp_total; }
                    else if (dc.wk_vdefer == 2) {   /* p1fix: the raw spans; the recorder converts */
                        const LONGLONG tw = timed ? p1_tsc() : 0;
                        if (p1_a_raw_plan(&layout, &rv, &sg)) {
                            d.flags |= P1_D_RAW; d.vbytes = (u32)sg.bytes;
                            if (dc.inl) d.flags |= P1_D_INL;
                            run = p1_a_refs_run();
                        } else { d.flags |= P1_D_LIVE | P1_D_SYNC; d.why = P1_LIVE_BIG; }
                        if (timed) cx->n[P1S_T_RAW] += (p1_tsc() - tw) * tk;
                    } else { d.flags |= P1_D_VERTS; d.vbytes = dc.n_verts * layout.stride; cx->n[P1S_CONV]++; }
                    if (dc.vx_pending || dc.wk_vdefer == 1 || dc.raw == 1) {   /* cannot happen (refused / off under P1) */
                        d.flags = (d.flags & ~(P1_D_GP | P1_D_VERTS | P1_D_RAW | P1_D_INL)) | P1_D_LIVE | P1_D_SYNC;
                        d.why = P1_LIVE_BIG; d.vbytes = 0;
                    }
                }
            }
            dc.wk_vdefer = 0;   /* (A's context: the conversion, if any, is the recorder's) */
        }
    }
#undef P1_MOVIE
    /* gpcopy (P1_GPCOPY=n): the pulled image's ring room now and its copies posted, so the workers copy while A
     * captures the textures / program and writes the record. Failing room: today's path (the image into the record). */
    int gpc_early = 0;
    if (__builtin_expect(g_p1_gpc_on, 0) && s_p1_gpd.map && (d.flags & P1_D_GP)) {
        gpc_early = 1;
        if (p1_gpd_alloc(d.vbytes, &d.gpd_off, &d.gpd_end)) {
            const LONGLONG tv = timed ? p1_tsc() : 0;
            d.flags |= P1_D_GPD;
            if (s_p1_cfg.verify) d.flags |= P1_D_GPCPU;   /* the checks read the record's copy */
            d.gpc_end = p1_gpc_post_image(s_p1_gpd.map + d.gpd_off);
            cx->gn[P1G_DIRECT]++; cx->gn[P1G_BYTES] += d.vbytes;
            if (!(d.flags & P1_D_GPCPU)) cx->n[P1S_GP]++;   /* (with a record copy: counted below) */
            if (timed) cx->n[P1S_T_COPY] += (p1_tsc() - tv) * tk;
        }
    }
    cx->n[P1S_DRAWS]++;
    if (d.flags) cx->n[P1S_CAPTURED]++;

    /* p1k2 P1_DIR: colour target 0's surface_get key, decided on A's register copy (current_surface's inputs). */
    if (drawable && s_p1_cfg.dir) {
        if (!ap) {
            rsx_dsp_surface sf;
            rsx_dsp_get_surface(R, &sf);
            d.dir[0] = sf.color_location[0]; d.dir[1] = sf.color_offset[0]; d.dir[2] = ld_surface_key_pitch(&sf, 0);
            d.dir[3] = sf.clip_w; d.dir[4] = sf.clip_h; d.dir[5] = sf.color_format;
            d.dir_on = 1;
            cx->n[P1S_DIR_SENT]++;
        } else if (ap->dir_on) { memcpy(d.dir, ap->dir, sizeof d.dir); d.dir_on = 1; }   /* ACUT S3: A decided it */
    }
    /* What the translation reads besides the vertices, for draws it gets to. */
    const u8* fp_bytes = NULL;
    p1_cap caps[RSX_DSP_NUM_TEXTURES + RSX_DSP_NUM_VERTEX_TEXTURES];
    const u8* cap_src[RSX_DSP_NUM_TEXTURES + RSX_DSP_NUM_VERTEX_TEXTURES];
    u8 cap_send[RSX_DSP_NUM_TEXTURES + RSX_DSP_NUM_VERTEX_TEXTURES];
    u32 n_caps = 0;
    u64 data_bytes = 0;
    LONGLONG tt = timed ? p1_tsc() : 0;
    if (!ap) {
        if (drawable) fp_bytes = p1_a_texfp(R, &d, caps, cap_src, cap_send, &n_caps, &data_bytes, timed, tk, tt);
    } else if (ap->aflags & ACA_DRAWABLE) {
        /* ACUT S3: A's part, as A made it. Also when this fetch found the draw not drawable after all (A's guess was
         * wrong: counted by the worker): A's trackers already took it, so the recorder's mirror must get it too. */
        fp_bytes = p1_dref_take(ap, &d, caps, cap_src, cap_send, &n_caps, &data_bytes);
    }
    (void)tt;

    /* The record: header, occurrence map / raw indices, cuts, gp block, raw block + references, vertices / image /
     * raw spans, program, captures. */
    const LONGLONG tr = timed ? p1_tsc() : 0;
    const u32 vflags = P1_D_GP | P1_D_VERTS | P1_D_RAW;
    u32 occ_bytes = d.refs_remapped && (d.flags & vflags) ? d.n_source_refs * 4u : 0u;
    const u8* occ_src = (const u8*)dc.ref_remap.occurrence_to_unique;
    if (occ_bytes && dc.w2_idx) {   /* W2_IDX: the raw 16-bit indices (half the bytes, no map made) */
        occ_bytes = d.n_source_refs * 2u; occ_src = (const u8*)dc.w2_ib;
        d.flags |= P1_D_W2IDX; d.w2_lo = dc.w2_lo;
        cx->n[P1S_W2IDX]++;
        /* ACUT P1_IBDIRECT: the fetch's pass wrote them into the GPU ring already; the record keeps only their place
         * (P1_IBD_VERIFY / P1_VERIFY: today's copy too, dc.w2_ib is then the staging copy) */
        if (fx->ibd_ok && fx->ibd_n == d.n_source_refs &&
            (dc.w2_ib == fx->ibd_cur || s_p1_acut.ibd_verify)) {
            d.flags |= P1_D_IBD; d.ibd_off = fx->ibd_off; d.ibd_end = fx->ibd_end;
            if (!s_p1_acut.ibd_verify) occ_bytes = 0;
            cx->in[P1I_DRAWS]++; cx->in[P1I_BYTES] += (long long)d.n_source_refs * 2;
            fx->ibd_ok = 0;
        }
    }
    if (fx->ibd_ok) { cx->in[P1I_UNUSED]++; fx->ibd_ok = 0; }   /* ACUT: taken, not this record's (skipped) */
    u32 cut_bytes = (d.flags & vflags) ? d.n_cuts * 4u : 0u;
    const u32 gp_bytes = (d.flags & P1_D_GP) ? P1_GP_HEAD + d.layout.count * (u32)sizeof(rsx_vertex_fetch_attr) : 0u;
    u32 rv_bytes = (d.flags & P1_D_RAW) ? P1_RV_HEAD + d.layout.count * (u32)sizeof(rsx_vertex_fetch_attr) : 0u;
    u64 ref_bytes = (d.flags & P1_D_RAW) && !run ? (u64)d.n_refs * sizeof(rsx_vertex_ref) : 0u;
    u64 vb = (d.flags & vflags) ? d.vbytes : 0u;
    if (gpc_early) { if ((d.flags & P1_D_GPD) && !(d.flags & P1_D_GPCPU)) vb = 0; }   /* gpcopy: placed above */
    else if (s_p1_gpd.req && (d.flags & P1_D_GP)) {   /* gpdirect: the image goes to the GPU ring (the record keeps none) */
        if (!s_p1_gpd.map) cx->gn[P1G_FB_OFF]++;
        else if (p1_gpd_alloc(d.vbytes, &d.gpd_off, &d.gpd_end)) {
            d.flags |= P1_D_GPD;
            if (s_p1_cfg.verify) d.flags |= P1_D_GPCPU;   /* the checks read the record's copy */
            else vb = 0;
        }
    }
    if ((u64)occ_bytes + cut_bytes + gp_bytes + rv_bytes + P1_A16(ref_bytes) + vb > s_p1_ring.cap / 4u) {   /* too big for the ring: fetched live */
        d.flags = (d.flags & ~(vflags | P1_D_W2IDX | P1_D_INL | P1_D_GPD | P1_D_GPCPU | P1_D_IBD)) | P1_D_LIVE | P1_D_SYNC; d.why = P1_LIVE_BIG;
        occ_bytes = cut_bytes = rv_bytes = 0; ref_bytes = 0; vb = 0; d.vbytes = 0;
        d.layout = layout;
    }
    const u32 gpb = (d.flags & P1_D_GP) ? gp_bytes : 0u;
    const u32 fp_bytes_n = fp_bytes ? d.fp_size : 0u;
    u64 total = (u64)P1_DRAW_HEAD + P1_A16(occ_bytes) + P1_A16(cut_bytes) + gpb + rv_bytes + P1_A16(ref_bytes) +
                P1_A16((u64)vb) + P1_A16(fp_bytes_n) + (u64)n_caps * sizeof(p1_cap) + data_bytes;
    if (total > s_p1_ring.cap / 4u) {   /* the texture bytes do not fit: the recorder reads them while A waits */
        d.flags |= P1_D_SYNC; if (!d.why) d.why = P1_LIVE_REC;
        for (u32 i = 0; i < n_caps; i++) { caps[i].flags &= ~P1_CAP_DATA; cap_src[i] = NULL; }
        data_bytes = 0;
        total = (u64)P1_DRAW_HEAD + P1_A16(occ_bytes) + P1_A16(cut_bytes) + gpb + rv_bytes + P1_A16(ref_bytes) +
                P1_A16((u64)vb) + P1_A16(fp_bytes_n) + (u64)n_caps * sizeof(p1_cap);
    }
    if (d.flags & P1_D_LIVE) cx->n[P1S_LIVE]++;
    if (d.why) cx->n[P1S_LIVE_WHY + (d.why & 7u)]++;
    u8* p = cx->wr == P1_WR_RING ? p1_reserve((u32)total) : p1_xw_reserve(cx, (u32)total);
    u32 o = P1_DRAW_HEAD;
    d.o_occ = o;
    if (occ_bytes) { memcpy(p + o, occ_src, occ_bytes); o += P1_A16(occ_bytes); }
    d.o_cuts = o;
    if (cut_bytes) { memcpy(p + o, dc.cuts, cut_bytes); o += P1_A16(cut_bytes); }
    d.o_gp = o;
    if (gpb) {
        p1_gp* gb = (p1_gp*)(p + o);
        memset(gb, 0, P1_GP_HEAD);
        memcpy(gb->c, dc.gp_c, sizeof gb->c);
        gb->nc = dc.gp_nc; gb->total = dc.gp_total;
        gb->base_offset = dc.fetch_plan.base_offset; gb->divider_mask = dc.fetch_plan.divider_mask;
        gb->ref0 = dc.refs[0];
        gb->n_attr = d.layout.count; gb->n_grp = dc.gp_n_grp; gb->n_const = dc.gp_n_const; gb->const_at = dc.gp_const_at;
        for (u32 i = 0; i < dc.gp_n_grp && i < RSX_DSP_NUM_VERTEX_ATTR + 1u; i++) { gb->grp_dst[i] = dc.gp_dst[i]; gb->grp_bytes[i] = dc.gp_bytes[i]; }
        rsx_vertex_fetch_attr* at = (rsx_vertex_fetch_attr*)(p + o + P1_GP_HEAD);
        for (u32 s = 0; s < d.layout.count; s++) at[s] = dc.fetch_plan.attr[d.layout.attrs[s]];
        o += gpb;
    }
    d.o_rv = o;
    if (rv_bytes) {   /* p1fix: the plan as A's fetch made it, the spans' places, the references */
        p1_rv* rb = (p1_rv*)(p + o);
        memset(rb, 0, P1_RV_HEAD);
        rb->n_attr = d.layout.count; rb->run = (u32)run;
        rb->inl = dc.fetch_plan.inline_data != NULL; rb->inline_bytes = dc.fetch_plan.inline_bytes;
        rb->ref0 = dc.refs[0];
        rb->base_offset = dc.fetch_plan.base_offset; rb->divider_mask = dc.fetch_plan.divider_mask;
        rb->n_seg = sg.n;
        memcpy(rb->span_off, rv.span_off, sizeof rb->span_off);
        rsx_vertex_fetch_attr* at = (rsx_vertex_fetch_attr*)(p + o + P1_RV_HEAD);
        for (u32 s = 0; s < d.layout.count; s++) { at[s] = dc.fetch_plan.attr[d.layout.attrs[s]]; at[s].stable_base = NULL; }
        o += rv_bytes;
        if (ref_bytes) {
            rb->o_refs = o;
            memcpy(p + o, dc.refs, (size_t)ref_bytes);
            o += (u32)P1_A16(ref_bytes);
        }
        cx->n[P1S_RAW]++; cx->n[P1S_RAWBYTES] += (long long)vb; cx->n[P1S_REFBYTES] += (long long)ref_bytes;
        cx->n[P1S_SEGS] += sg.n;
        if (run) cx->n[P1S_RAWRUN]++;
        if (d.flags & P1_D_INL) { cx->n[P1S_INL]++; cx->n[P1S_INLBYTES] += (long long)vb; }
    }
    d.o_verts = o;
    if ((d.flags & P1_D_GPD) && !gpc_early) {   /* gpdirect: written once, in order, never read back (write-combined memory) */
        const LONGLONG tv = timed ? p1_tsc() : 0;
        /* (P1_GPNT=1: streaming stores; unset: p1_a_gp_image. ACUT S3: the sub-ring's place, p1_gsub_map) */
        p1_a_gp_image_ring(__builtin_expect(s_acw.on, 0) ? p1_gsub_map(d.gpd_off) : s_p1_gpd.map + d.gpd_off);
        cx->gn[P1G_DIRECT]++; cx->gn[P1G_BYTES] += d.vbytes;
        if (!(d.flags & P1_D_GPCPU)) cx->n[P1S_GP]++;   /* (with a record copy: counted below) */
        if (timed) cx->n[P1S_T_COPY] += (p1_tsc() - tv) * tk;
    }
    if (vb) {
        const LONGLONG tv = timed ? p1_tsc() : 0;
        if (d.flags & P1_D_GP) { p1_a_gp_image(p + o); cx->n[P1S_GP]++; cx->n[P1S_GPBYTES] += (long long)vb; }
        else if (d.flags & P1_D_RAW) {
            u32 so = 0;
            for (u32 i = 0; i < sg.n; i++) { memcpy(p + o + so, sg.src[i], sg.len[i]); so += P1_A16(sg.len[i]); }
        } else { memcpy(p + o, dc.compact_verts, (size_t)vb); cx->n[P1S_VBYTES] += (long long)vb; }   /* (p1fix: float4 bytes only) */
        o += (u32)P1_A16(vb);
        if (timed) cx->n[P1S_T_COPY] += (p1_tsc() - tv) * tk;
    }
    d.o_fp = o;
    if (fp_bytes_n) {
        memcpy(p + o, fp_bytes, fp_bytes_n); o += P1_A16(fp_bytes_n);
        cx->n[P1S_FP_SENT]++; cx->n[P1S_FP_BYTES] += fp_bytes_n;
    } else d.fp_new = 0;
    d.o_caps = o;
    d.n_caps = n_caps;
    p1_cap* pc = (p1_cap*)(p + o);
    o += n_caps * (u32)sizeof(p1_cap);
    for (u32 i = 0; i < n_caps; i++) {
        pc[i] = caps[i];
        if (caps[i].flags & P1_CAP_DATA) {
            pc[i].o_data = o;
            memcpy(p + o, cap_src[i], caps[i].span);
            o += P1_A16(caps[i].span);
            if (caps[i].flags & P1_CAP_TEX) { cx->n[P1S_TEX_SENT]++; cx->n[P1S_TEX_BYTES] += caps[i].span; }
            else cx->n[P1S_VTEX_BYTES] += caps[i].span;
        }
        if (cap_send[i] && !ap) {   /* the recorder has this content now: from the bytes, or read by it while A waits */
            p1_tct_t* e = p1_tct_find(caps[i].loc, caps[i].off, caps[i].span);   /* (ACUT S3: a worker's -- A did it) */
            if (e) { e->sent = e->hash; e->sent_valid = 1; }
        }
    }
    if (__builtin_expect(g_acut_w_on, 0) && cx->wr == P1_WR_RING) d.pad3 = (u32)g_acut_draw_n;   /* ACUT S3: the seq, checked by the workers */
    memcpy(p + 16, (const u8*)&d + 16, sizeof d - 16);   /* the header is p1_commit's */
    if (cx->wr == P1_WR_RING) p1_commit(p, P1_OP_DRAW, (u32)total);
    else p1_xw_commit(cx, p, (u32)total);
    if (cx->wr == P1_WR_RING) {
        s_p1_ring.pub_draws++;
        /* p1fix: the bulk payload does not count toward P1_CHUNK_KB */
        s_p1_ring.pub_bulk += (u64)P1_A16(occ_bytes) + P1_A16(cut_bytes) + P1_A16(ref_bytes) + P1_A16((u64)vb) +
                              P1_A16(fp_bytes_n) + data_bytes;
    }
    { const LONGLONG te = p1_tsc(); if (timed) cx->n[P1S_T_REC] += (te - tr) * tk; cx->n[P1S_T_CAP] += te - t0; }
    if (cx->wr == P1_WR_RING) {
        if ((d.flags & P1_D_SYNC) || s_p1_cfg.verify) { if (d.flags & P1_D_SYNC) cx->n[P1S_SYNC]++; p1_a_drain(); }
        else p1_publish_chunk();
    }
    return d.flags;
}
/* A's capture (today's p1_a_end body). head_done: ACUT S3's own captures on A (the END effects applied already). */
static u32 p1_cap_core_a(u32 method, u32 arg, int head_done) { return p1_cap_core_i(&s_p1_cx_a, method, arg, NULL, head_done); }
/* ACUT S3: a capture worker's (or ACUT_VERIFY's second capture on A) with A's DRAWREF. */
static u32 p1_cap_core_x(const p1_cx* cx, u32 method, u32 arg, const p1_dref* ap) { return p1_cap_core_i(cx, method, arg, ap, 0); }
/* END on A: capture the draw and write its record (the END word with it). ACUT S3: with capture workers, A writes the
 * DRAWREF instead (p1_acut_a_end, rsx_acut.inc). */
static void p1_a_end(u32 method, u32 arg)
{
    if (__builtin_expect(g_acut_front, 0)) g_acut_draw_n++;
    if (__builtin_expect(g_acut_w_on, 0)) { p1_acut_a_end(method, arg); return; }
    (void)p1_cap_core_a(method, arg, 0);
}

/* ------------------------------------------------------------ A: events */

/* A label / semaphore / reference / report / 2D word (rsx_live_draw_vtx_join). p1fix: nothing to publish -- the guest
 * sees only what A wrote, and every guest read of the draws before it is in their records already (DESIGN section 1:
 * capture before the next release; section 3: chunk cuts at ~400 draws, flips and forced points). P1_VERIFY still
 * drains here (the recorder re-reads guest memory); P1_PUB_SYNC=1 publishes as p1s2 did. */
static void p1_a_sync_point(void)
{
    s_p1_n[P1S_SYNCPTS]++;
    if (__builtin_expect(g_p1_gpc_on, 0)) p1_gpc_fence(P1GC_JOIN);   /* gpcopy back-stop (cellGcmSys.c tags its own first) */
    if (s_p1_cfg.verify) p1_a_drain();
    else if (s_p1_cfg.pub_sync) { p1_mb_close(); p1_publish(P1_PUB_SYNC); }
}
/* p1fix: the end of a walker pass (cellGcmSys.c, after its own vtx_join): A may park for the producer next, so what it
 * has goes to the recorder now. */
void rsx_live_draw_p1_kick(void)
{
    if (!g_ld_p1_on || t_p1_role != P1_ROLE_A) return;
    if (__builtin_expect(g_p1_gpc_on, 0)) p1_gpc_fence(P1GC_PASS);   /* gpcopy back-stop (GET / references / park next) */
    p1_mb_close();
    p1_publish(P1_PUB_PASS);
}
static void p1_a_flush(void)
{
    s_p1_n[P1S_FLUSHES]++;
    p1_a_push(P1_OP_FLUSH, NULL, 0, -1);
    p1_a_drain();
}
/* 1:1 NV3089 blits. The answer ("the GPU copied it into a live VRAM surface") only matters to cellGcmSys.c with
 * LD_BLIT_GUEST_SKIP=1 and a VRAM destination: then A drains and takes the recorder's real answer (P1_BLIT=1), or
 * says "not copied" (P1_BLIT=0: A does the guest copy too, counted as kept). */
static int p1_a_blit(const u32* a)
{
    s_p1_n[P1S_BLITS]++;
    p1_a_push(P1_OP_BLIT, a, 8, -1);   /* p1fix: with the chunk (the drain below publishes when A needs the answer) */
    if (!s_p1_cfg.blit_skip || a[3] != 0u) return 0;   /* nobody reads the answer */
    if (!s_p1_cfg.blit) { s_p1_n[P1S_BLIT_KEPT]++; return 0; }
    s_p1_n[P1S_BLIT_DRAIN]++;
    p1_a_drain();
    return s_p1_rc.blit_result;
}
/* At most P1_DEPTH frames between A's flips and the recorder's. */
static void p1_a_depth_wait(void)
{
    const LONG want = s_p1_ring.presents_a - s_p1_cfg.depth;
    if (__atomic_load_n(&s_p1_ring.presents_r, __ATOMIC_ACQUIRE) >= want) return;
    const LONGLONG t0 = p1_tsc();
    P1_A_WAIT_UNTIL(__atomic_load_n(&s_p1_ring.presents_r, __ATOMIC_ACQUIRE) >= want);
    s_p1_n[P1S_W_DEPTH_T] += p1_tsc() - t0;
    s_p1_n[P1S_W_DEPTH_N]++;
}
static int p1_want_on(void)
{
    return g.ready && !g_ld_movie_mode && g_ld_frames >= 60u && (!s_p1_cfg.ab || s_p1_cfg.want);
}
/* A method flip (E920 / E924 / E944): the recorder dispatches the word (sink_flip presents) at its place. */
static void p1_a_flipw(u32 method, u32 arg)
{
    const u32 a[2] = { method, arg };
    s_p1_n[P1S_FLIPS]++;
    p1_a_push(P1_OP_FLIPW, a, 2, P1_PUB_FLIP);
    s_p1_wa.frame++;
    InterlockedIncrement(&s_p1_ring.presents_a);
    if (!p1_want_on()) { p1_a_stop(); return; }
    p1_a_depth_wait();
}

/* P1 off: the recorder finishes everything, the walker goes on alone. */
static void p1_a_stop(void)
{
    if (!g_ld_p1_on || t_p1_role != P1_ROLE_A) return;
    if (__builtin_expect(g_acut_w_on, 0)) p1_acut_stop();   /* ACUT S3: every capture done, the workers parked */
    if (s_p1_cfg.ck) p1_a_ck_finish();   /* p1k2: every chunk translated and submitted */
    p1_a_drain();
    p1_tl_move(-1);   /* p1k2 P1_TLS: the serial walker's copies get the recorder's values (the recorders are idle) */
    __atomic_store_n(&g_ld_p1_on, 0, __ATOMIC_SEQ_CST);
    t_p1_role = P1_ROLE_SERIAL;
    t_ld_dc = &s_dc_main;
    t_ld_rsx = NULL;
    s_dc_main.p1_vsrc = NULL; s_dc_main.p1_img = NULL; s_dc_main.p1_gpd_va = 0; s_dc_main.p1_ibd_va = 0;   /* (ACUT: + p1_ibd_va) */
    s_reuse.valid = 0;
    s_dq.producer = GetCurrentThreadId();   /* the pipeline requests are the walker's again (the recorder is idle) */
    s_p1_n[P1S_STOPS]++;
}

static DWORD WINAPI p1_r_main(void* arg);
static void p1_pin_plan(void);
/* A's physical core (and its SMT sibling): its affinity when pinned to one core, else the processor it runs on. */
static KAFFINITY p1_core_of_self(void)
{
    GROUP_AFFINITY ga;
    memset(&ga, 0, sizeof ga);
    KAFFINITY mine = 0;
    if (GetThreadGroupAffinity(GetCurrentThread(), &ga) && ga.Group == 0 && __builtin_popcountll((unsigned long long)ga.Mask) <= 2)
        mine = ga.Mask;
    else {
        const DWORD n = GetCurrentProcessorNumber();
        mine = n < 64 ? (KAFFINITY)1 << n : 0;
    }
    if (!mine) return 0;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* buf = len ? (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)malloc(len) : NULL;
    KAFFINITY core = mine;
    if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore, buf, &len)) {
        for (DWORD at = 0; at < len;) {
            const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* e = (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)((const u8*)buf + at);
            if (!e->Size) break;
            if (e->Relationship == RelationProcessorCore && e->Processor.GroupMask[0].Group == 0 &&
                (e->Processor.GroupMask[0].Mask & mine))
                core |= e->Processor.GroupMask[0].Mask;
            at += e->Size;
        }
    }
    free(buf);
    return core;
}
/* P1 on, at a flip, after the walker presented it itself (the recorder is idle). */
static void p1_a_start(void)
{
    if (!s_p1_ring.buf) {
        s_p1_ring.cap = (u64)s_p1_cfg.ring_mb << 20;
        s_p1_ring.mask = s_p1_ring.cap - 1u;
        s_p1_ring.buf = (u8*)VirtualAlloc(NULL, (SIZE_T)s_p1_ring.cap, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        s_p1_tct = (p1_tct_t*)calloc(P1_TCT_N, sizeof(p1_tct_t));
        s_p1_rc.fp_scratch = (u8*)malloc(0x10000u + 64u);
        s_p1_kept = (p1_kept_t*)calloc(P1_KEPT_N, sizeof(p1_kept_t));
        s_p1_ring.r_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
        s_p1_ring.a_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (!s_p1_ring.buf || !s_p1_tct || !s_p1_rc.fp_scratch || !s_p1_kept || !s_p1_ring.r_ev || !s_p1_ring.a_ev) {
            fprintf(stderr, "[p1] off: no memory for the ring%c", 10);
            g_p1_enabled = 0;
            return;
        }
        s_p1_wa.tid = GetCurrentThreadId();
        s_p1_cfg.a_core = p1_core_of_self();
        p1_pin_plan();   /* p1k2: K=2 (or P1_PIN=2 / P1_PIN_LPS): each recorder's core, before they exist */
        if (s_p1_cfg.ck) {   /* p1k2: K chunk recorders */
            for (int r = 0; r < s_p1_cfg.k; r++) {
                s_p1_rec[r].id = r;
                s_p1_rec[r].ev = CreateEventA(NULL, FALSE, FALSE, NULL);
                s_p1_rec[r].thread = s_p1_rec[r].ev ? CreateThread(NULL, 4u << 20, p1_r_main, (void*)(intptr_t)r, 0, &s_p1_rec[r].tid) : NULL;
                if (!s_p1_rec[r].thread) { fprintf(stderr, "[p1] off: no recorder thread %d%c", r, 10); g_p1_enabled = 0; return; }
            }
            s_p1_ring.r_thread = s_p1_rec[0].thread; s_p1_ring.r_tid = s_p1_rec[0].tid;
        } else {
            s_p1_ring.r_thread = CreateThread(NULL, 4u << 20, p1_r_main, NULL, 0, &s_p1_ring.r_tid);
            if (!s_p1_ring.r_thread) { fprintf(stderr, "[p1] off: no recorder thread%c", 10); g_p1_enabled = 0; return; }
        }
    }
    if (s_acw.on && !s_acw.ready) p1_acut_check();   /* ACUT S3: the first start's refusals (before the ring is cut) */
    if (s_p1_gpd.req && !s_p1_gpd.tried) p1_gpd_create();   /* gpdirect: the GPU-visible ring, once */
    /* A's register copy starts from the recorder's (= the serial walker's so far) */
    memcpy(s_p1_rsx.regs, g.rsx.regs, sizeof s_p1_rsx.regs);
    memcpy(s_p1_rsx.vp, g.rsx.vp, sizeof s_p1_rsx.vp);
    s_p1_rsx.in_begin_end = g.rsx.in_begin_end; s_p1_rsx.current_primitive = g.rsx.current_primitive;
    s_p1_rsx.inline_len = g.rsx.inline_len;
    if (g.rsx.inline_len && g.rsx.inline_len <= RSX_DSP_INLINE_MAX_BYTES)   /* p1fix: A keeps the stream itself now */
        memcpy(s_p1_rsx.inline_data, g.rsx.inline_data, g.rsx.inline_len);
    memset(&s_p1_rsx.sink, 0, sizeof s_p1_rsx.sink);
    /* A's draw context continues the serial one (a BEGIN may be open: a flip inside BEGIN/END is not expected) */
    { draw_ctx* a = &s_p1_wa.a_dc;
      a->n_arr = s_dc_main.n_arr; memcpy(a->arr, s_dc_main.arr, sizeof a->arr[0] * s_dc_main.n_arr);
      a->n_idx = s_dc_main.n_idx; memcpy(a->idx, s_dc_main.idx, sizeof a->idx[0] * s_dc_main.n_idx);
      a->n_packets = s_dc_main.n_packets; a->fetch_ok = s_dc_main.fetch_ok; a->n_verts = a->n_refs = 0;
      a->n_source_refs = 0; a->refs_remapped = 0; a->w2_idx = 0; a->n_cuts = 0; a->inl = NULL; a->inl_bytes = a->inl_stride = 0;
      a->p1_vsrc = NULL; a->p1_img = NULL; a->p1_gpd_va = 0; a->p1_ibd_va = 0; }   /* (ACUT: + p1_ibd_va) */
    s_p1_wa.live = 0;
    for (u32 i = 0; i < P1_FP_SLOTS; i++) { s_p1_afp[i].valid = 0; s_p1_rfp[i].valid = 0; }
    for (u32 i = 0; i < P1_KEPT_N; i++) s_p1_kept[i].used = 0;
    /* The tracker starts from what the texture cache holds (the serial checks so far): nothing it has is sent again. */
    memset(s_p1_tct, 0, P1_TCT_N * sizeof(p1_tct_t));
    s_p1_tct_n = 0;
    s_p1_tct_gen++;   /* ACUT_TEXMEMO: every unit memo is stale */
    s_p1_wa.frame = g_ld_frames;
    for (u32 i = 0; i < g.n_textures; i++) {
        const texcache_t* te = &g.textures[i];
        if (!te->tex || te->location == ~0u) continue;
        rsx_dsp_texture t;
        memset(&t, 0, sizeof t);
        t.location = te->location; t.offset = te->offset; t.format = te->format; t.width = te->width;
        t.height = te->height; t.pitch = te->pitch; t.cubemap = te->cubemap; t.dimension = te->dimension;
        t.depth = te->depth; t.mipmaps = te->mipmaps;
        const u32 span = texture_source_span(&t);
        p1_tct_t* e = p1_tct_get(t.location, t.offset, span);
        if (e->used && e->hashed_frame > te->last_hash_frame) continue;   /* a more recent check of the key */
        e->used = 1; e->loc = t.location; e->off = t.offset; e->span = span;
        e->hash = e->sent = te->content_hash; e->sent_valid = 1; e->readable = 1;
        e->dirty_gen = te->dirty_gen; e->hashed_frame = te->last_hash_frame;
        e->dynamic_frame = te->dynamic_frame; e->io_gen = te->io_gen;
    }
    s_p1_wa.mb = NULL; s_p1_wa.mb_n = 0;
    s_p1_ring.presents_a = s_p1_ring.presents_r = 0;
    s_p1_ring.pub_w = s_p1_ring.w; s_p1_ring.pub_draws = 0; s_p1_ring.pub_bulk = 0;
    s_p1_ring.rel_seen = __atomic_load_n(&s_p1_ring.rel, __ATOMIC_ACQUIRE);   /* p1fix (the recorder is idle: = w) */
    s_p1_wa.mb_pk_pairs = 0;
    t_ld_dc = &s_p1_wa.a_dc;
    t_ld_rsx = &s_p1_rsx;
    t_p1_role = P1_ROLE_A;
    s_p1_n[P1S_STARTS]++;
    if (!s_p1_cfg.ck) p1_tl_move(0);   /* p1k2 P1_TLS: the step-2 recorder's copies start from the walker's values */
    /* the single-producer pipeline queue is the recorder's while P1 runs (p1k2 chunk mode: the next chunk's; the baton
     * moves it) */
    s_dq.producer = s_p1_cfg.ck ? s_p1_rec[s_p1_cks.head % (u64)s_p1_cfg.k].tid : s_p1_ring.r_tid;
    if (s_acw.on) p1_acut_start();   /* ACUT S3: the workers take A's register copy and the log from here */
    __atomic_store_n(&g_ld_p1_on, 1, __ATOMIC_SEQ_CST);
    if (s_p1_cfg.ck) p1_a_ck_open();   /* p1k2: the first chunk (its snapshot: the register copy just made) */
}
/* A flip from the walker (the present hook). 1: handed to the recorder. */
static int p1_a_present(u32 buffer_id)
{
    if (!g_ld_p1_on || t_p1_role != P1_ROLE_A) return 0;
    s_p1_n[P1S_FLIPS]++;
    p1_a_push(P1_OP_PRESENT, &buffer_id, 1, P1_PUB_FLIP);
    s_p1_wa.frame++;
    InterlockedIncrement(&s_p1_ring.presents_a);
    if (!p1_want_on()) { p1_a_stop(); return 1; }
    p1_a_depth_wait();
    return 1;
}
static void p1_a_after_serial_present(void)
{
    if (g_ld_p1_on || g_p1_in_sink_flip || g_p1_enabled <= 0 || t_p1_role != P1_ROLE_SERIAL) return;
    if (s_p1_wa.tid && s_p1_wa.tid != GetCurrentThreadId()) return;   /* only the walker starts it */
    if (p1_want_on()) p1_a_start();
}
/* The present: today's, or handed to the recorder while P1 runs. Unset P1: ld_present_body as before. */
void rsx_live_draw_present(u32 buffer_id)
{
    if (__builtin_expect(g_p1_enabled > 0, 0)) {
        if (t_p1_role == P1_ROLE_R) { ld_present_body(buffer_id); return; }
        if (p1_a_present(buffer_id)) return;
        ld_present_body(buffer_id);
        p1_a_after_serial_present();
        return;
    }
    ld_present_body(buffer_id);
}

/* ------------------------------------------------------------ recorder */

static void p1_ra_note(void* table, void* ra)
{
    struct { void* ra; long long n; int said; }* t = table;
    for (int i = 0; i < P1_MISS_N; i++) {
        if (t[i].ra == ra) { t[i].n++; return; }
        if (!t[i].ra) { t[i].ra = ra; t[i].n = 1; return; }
    }
}
static const u8* p1_r_guest_ptr(u32 location, u32 offset, u32 min_bytes, void* ra)
{
    const p1_draw* d = s_p1_rc.cur;
    if (d) {
        if (d->fp_kind != P1_FP_NONE && location == d->fp_loc && offset == d->fp_off) {
            if (d->fp_kind == P1_FP_NULL) return NULL;
            const p1_fp_slot* s = &s_p1_rfp[d->fp_slot];
            if (s->valid && s->loc == location && s->off == offset) {
                if (min_bytes <= s->size + 16u) return s->bytes;
                /* a longer read (an older, longer program's memo at this address): the bytes differ inside this
                 * program (its end bit), so what follows does not change the answer */
                if (min_bytes <= 0x10000u + 64u) {
                    memcpy(s_p1_rc.fp_scratch, s->bytes, s->size);
                    memset(s_p1_rc.fp_scratch + s->size, 0xFF, 0x10000u + 64u - s->size);
                    return s_p1_rc.fp_scratch;
                }
            }
        }
        const p1_cap* c = (const p1_cap*)((const u8*)d + d->o_caps);
        for (u32 i = 0; i < d->n_caps; i++)
            if ((c[i].flags & P1_CAP_DATA) && c[i].loc == location && c[i].off == offset && min_bytes <= c[i].span) {
                s_p1_rc.used_caps |= 1u << i;
                return (const u8*)d + c[i].o_data;
            }
        if (s_p1_rc.late_on) {   /* bytes an earlier record carried for this content? */
            const u32 span = texture_source_span(&s_p1_rc.late_t);
            const p1_kept_t* k = &s_p1_kept[p1_tct_index(location, offset, span) & (P1_KEPT_N - 1u)];
            if (k->used && k->loc == location && k->off == offset && k->span == span && k->hash == s_p1_rc.late_hash &&
                min_bytes <= span)
                return k->bytes;
            s_p1_rc.late_hit = 1;
        } else if (!(d->flags & P1_D_SYNC)) { s_p1_n[P1S_MISS]++; p1_ra_note(s_p1_miss, ra); }
    } else { s_p1_n[P1S_OUTSIDE]++; p1_ra_note(s_p1_out, ra); }
    return g.guest_ptr ? g.guest_ptr(g.guest_user, location, offset, min_bytes) : NULL;
}
/* LD_UNDRAWN_GUEST's probe of a never-drawn surface: the surface is the recorder's; it reads it live (counted). */
static const u8* p1_probe_ptr(u32 location, u32 offset, u32 min_bytes)
{
    if (t_p1_role != P1_ROLE_R) return guest_ptr(location, offset, min_bytes);
    s_p1_n[P1S_PROBE]++;
    return g.guest_ptr ? g.guest_ptr(g.guest_user, location, offset, min_bytes) : NULL;
}
static void p1_r_keep_unused(const p1_draw* d)   /* texture bytes a record carried and no decode read, kept */
{
    const p1_cap* c = (const p1_cap*)((const u8*)d + d->o_caps);
    for (u32 i = 0; i < d->n_caps; i++) {
        if (!(c[i].flags & P1_CAP_DATA) || !(c[i].flags & P1_CAP_TEX) || ((s_p1_rc.used_caps >> i) & 1u)) continue;
        p1_kept_t* k = &s_p1_kept[p1_tct_index(c[i].loc, c[i].off, c[i].span) & (P1_KEPT_N - 1u)];
        if (c[i].span > k->cap) {
            u8* nb = (u8*)realloc(k->bytes, c[i].span);
            if (!nb) { k->used = 0; continue; }
            k->bytes = nb; k->cap = c[i].span;
        }
        memcpy(k->bytes, (const u8*)d + c[i].o_data, c[i].span);
        k->loc = c[i].loc; k->off = c[i].off; k->span = c[i].span; k->hash = c[i].hash; k->used = 1;
        s_p1_n[P1S_KEPT]++;
    }
}
static const p1_cap* p1_r_find_tex(const rsx_dsp_texture* t)
{
    const p1_draw* d = s_p1_rc.cur;
    if (!d) return NULL;
    const u32 span = texture_source_span(t);
    const p1_cap* c = (const p1_cap*)((const u8*)d + d->o_caps);
    for (u32 i = 0; i < d->n_caps; i++)
        if ((c[i].flags & P1_CAP_TEX) && c[i].loc == t->location && c[i].off == t->offset && c[i].span == span) return &c[i];
    return NULL;
}
static u64 p1_r_tex_live_hash(const rsx_dsp_texture* t, int* readable)
{
    const int l0 = t_p1_live;
    t_p1_live = 1;
    const u64 h = texture_content_hash(t, readable);
    t_p1_live = l0;
    return h;
}
static int p1_r_tex_hash(const rsx_dsp_texture* t, u64* hash, int* readable)
{
    const p1_cap* c = p1_r_find_tex(t);
    if (!c) { s_p1_n[P1S_TEXN]++; return 0; }
    *hash = c->hash;
    *readable = (c->flags & P1_CAP_READABLE) != 0;
    if (s_p1_cfg.verify) {   /* guest memory now (A waits for every draw) */
        int rd = 0;
        const u64 h = p1_r_tex_live_hash(t, &rd);
        if (rd != *readable || (rd && h != *hash)) s_p1_n[P1S_V_TEXLIVE]++;
    }
    return 1;
}
static void p1_r_tex_late_begin(const rsx_dsp_texture* t, u64 hash)
{
    s_p1_rc.late_on = 1; s_p1_rc.late_hit = 0; s_p1_rc.late_t = *t; s_p1_rc.late_hash = hash;
}
static int p1_r_tex_late_live(void) { return s_p1_rc.late_on && s_p1_rc.late_hit; }
static void p1_r_tex_late_end(void)   /* a decode that read guest memory itself: was it what A saw? */
{
    if (s_p1_rc.late_on && s_p1_rc.late_hit) {
        s_p1_n[P1S_LATE]++;
        int rd = 0;
        const u64 h = p1_r_tex_live_hash(&s_p1_rc.late_t, &rd);
        if (!rd || h != s_p1_rc.late_hash) s_p1_n[P1S_STALE]++;
    }
    s_p1_rc.late_on = 0;
}

/* A fetch plan over A's raw copy of a pulled draw (stable_base into the record's image) and its run of references in
 * dc.refs. Guest memory is never read: the plan's guest_ptr answers NULL (every element lies in the stable range). */
static const u8* p1_r_noguest(void* user, u32 location, u32 offset, u32 min_bytes)
{
    (void)user; (void)location; (void)offset; (void)min_bytes;
    s_p1_n[P1S_MISS]++;
    return NULL;
}
static int p1_r_gp_plan(const p1_draw* d, rsx_vertex_fetch_plan* fp)
{
    if (!d || !(d->flags & P1_D_GP)) return 0;
    const p1_gp* gb = (const p1_gp*)((const u8*)d + d->o_gp);
    if (gb->n_attr != d->layout.count) return 0;
    const u8* img = (const u8*)d + d->o_verts;
    if ((d->flags & P1_D_GPD) && !(d->flags & P1_D_GPCPU)) {   /* gpdirect: no record copy: read A's ring (uncached) */
        if (d->gpc_end) p1_gpc_r_wait(d->gpc_end);   /* gpcopy (review): the copies done before the ring is read */
        img = s_p1_gpd.map + d->gpd_off;
        s_p1_gn[P1G_R_RINGREAD]++;
    }
    const rsx_vertex_fetch_attr* at = (const rsx_vertex_fetch_attr*)((const u8*)gb + P1_GP_HEAD);
    memset(fp, 0, sizeof *fp);
    fp->layout = d->layout;
    fp->layout.raw = 0;
    memset(fp->layout.raw_kind, 0, sizeof fp->layout.raw_kind); memset(fp->layout.raw_in, 0, sizeof fp->layout.raw_in);
    memset(fp->layout.raw_words, 0, sizeof fp->layout.raw_words); memset(fp->layout.raw_off, 0, sizeof fp->layout.raw_off);
    fp->base_offset = gb->base_offset; fp->divider_mask = gb->divider_mask;
    fp->guest_ptr = p1_r_noguest; fp->guest_user = NULL;
    for (u32 s = 0; s < d->layout.count; s++) {
        rsx_vertex_fetch_attr* f = &fp->attr[d->layout.attrs[s]];
        *f = at[s];
        f->stable_base = (f->desc.type && f->desc.size) ? img + gb->c[4 + 2 * s] : NULL;
    }
    if (!d->n_refs || !reserve_refs(d->n_refs)) return 0;
    rsx_vertex_fill_run_refs(dc.refs, gb->ref0.vertex_id, gb->ref0.base_index, d->n_refs);
    dc.n_refs = d->n_refs;
    return 1;
}
/* gp_fallback on the recorder (pulled pipeline not built yet): today's float4 conversion, from A's raw copy. */
static int p1_r_gp_fallback(u32 stride, u64* vb_bytes)
{
    const p1_draw* d = s_p1_rc.cur;
    dc.raw = 0;
    dc.p1_gpd_va = 0;   /* gpdirect: converted into the vertex ring instead */
    s_gp_n[GPN_FALLBACK]++; s_gp_wn[GPN_FALLBACK]++;
    s_p1_n[P1S_GP_FB]++;
    const u64 req = (u64)d->n_refs * stride;
    if (!stride || !p1_r_gp_plan(d, &dc.fetch_plan) || !reserve_compact_vertices(req)) return 0;
    if (!gg2_vfetch(&dc.fetch_plan, dc.refs, dc.n_refs, dc.compact_verts)) return 0;
    memcpy(g.vb_mapped + g.vb_used, dc.compact_verts, (size_t)req);
    *vb_bytes = req;
    return 1;
}
/* p1fix: the plan over a raw draw's record, as A's fetch made it before the conversion: the attributes A planned,
 * stable_base into the record's spans. Guest memory is never read (an element outside a span would ask p1_r_noguest,
 * a counted miss; the spans cover stable_first..stable_last, which are the references' min / max). An inline plan
 * stays "inline" (inline_data set: an attribute the stream does not carry takes its default, as on A). */
static int p1_r_raw_plan(const p1_draw* d, rsx_vertex_fetch_plan* fp)
{
    if (!d || !(d->flags & P1_D_RAW)) return 0;
    const p1_rv* rv = (const p1_rv*)((const u8*)d + d->o_rv);
    if (rv->n_attr != d->layout.count || d->layout.count > RSX_DSP_NUM_VERTEX_ATTR) return 0;
    const rsx_vertex_fetch_attr* at = (const rsx_vertex_fetch_attr*)((const u8*)rv + P1_RV_HEAD);
    const u8* data = (const u8*)d + d->o_verts;
    memset(fp, 0, sizeof *fp);
    fp->layout = d->layout;
    fp->base_offset = rv->base_offset; fp->divider_mask = rv->divider_mask;
    fp->guest_ptr = p1_r_noguest; fp->guest_user = NULL;
    if (rv->inl) { fp->inline_data = data; fp->inline_bytes = rv->inline_bytes; }
    for (u32 s = 0; s < d->layout.count; s++) {
        rsx_vertex_fetch_attr* f = &fp->attr[d->layout.attrs[s]];
        *f = at[s];
        f->stable_base = rv->span_off[s] != ~0u ? data + rv->span_off[s] : NULL;
    }
    return 1;
}
/* p1fix: W_VDIRECT's choice (wk_vdirect_ok) for the recorder: wk_vdirect() is 0 while P1 runs (so the live / verify
 * fetches convert in full); the recorder converts a raw draw the way the serial walker would have. */
static int p1_r_vdirect_ok(const rsx_vertex_layout_plan* layout)
{
    if (__builtin_expect(!s_wk_init, 0)) wk_setup();
    const int m = g_wk_ab_off ? 0 : s_wk_vdirect;
    if (!m || s_wk_diag) return 0;
    if (m == 1 && layout->count != 1) return 0;
    const rsx_vertex_fetch_plan* plan = &dc.fetch_plan;
    if (!plan->layout.stride || plan->layout.stride != layout->stride || plan->inline_data || g_ld_edge_wait ||
        ld_vtx_recheck_on() || ld_movie_composite_ui_enabled() || g_ld_debug_layer_enabled)
        return 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        const rsx_vertex_fetch_attr* f = &plan->attr[attr];
        if (!f->desc.type || !f->desc.size) continue;
        if (!f->stable_base || f->desc.frequency > 1) return 0;
        if (attr == 0 && (f->desc.type < RSX_VTX_TYPE_SNORM16 || f->desc.type > RSX_VTX_TYPE_UINT8)) return 0;
    }
    return 1;
}
/* P1_VERIFY (p1fix): a raw draw's record against the live fetch (dc, just made from guest memory): the plan's
 * attributes and every captured byte, the references, and the float4s converted from the record against the live
 * conversion. */
static void p1_r_verify_raw(const p1_draw* d, const rsx_vertex_layout_plan* used)
{
    s_p1_n[P1S_V_RAWN]++;
    if (d->flags & P1_D_INL) s_p1_n[P1S_V_INLN]++;
    const p1_rv* rv = (const p1_rv*)((const u8*)d + d->o_rv);
    const rsx_vertex_fetch_plan* lp = &dc.fetch_plan;
    rsx_vertex_fetch_plan* rp = &s_p1_rc.vplan;
    if (!p1_r_raw_plan(d, rp)) { s_p1_n[P1S_V_RAW]++; return; }
    int bad = rp->base_offset != lp->base_offset || rp->divider_mask != lp->divider_mask ||
              (rp->inline_data != NULL) != (lp->inline_data != NULL);
    for (u32 s = 0; !bad && s < d->layout.count; s++) {
        const u32 at = d->layout.attrs[s];
        const rsx_vertex_fetch_attr* a = &lp->attr[at];
        const rsx_vertex_fetch_attr* b = &rp->attr[at];
        bad = memcmp(&a->desc, &b->desc, sizeof a->desc) != 0 || a->elem_size != b->elem_size || a->stride != b->stride ||
              memcmp(a->default_value, b->default_value, sizeof a->default_value) != 0 ||
              (a->stable_base != NULL) != (b->stable_base != NULL) || a->stable_first != b->stable_first ||
              a->stable_last != b->stable_last;
        if (!bad && a->stable_base && a->desc.type && a->desc.size)
            bad = memcmp(a->stable_base, b->stable_base, (size_t)(a->stable_last - a->stable_first) * a->stride + a->elem_size) != 0;
    }
    if (bad) s_p1_n[P1S_V_RAW]++;
    const rsx_vertex_ref* refs = NULL;
    if (rv->run) {
        if (d->n_refs > s_p1_rc.vrefs_cap) {
            rsx_vertex_ref* nr = (rsx_vertex_ref*)realloc(s_p1_rc.vrefs, (size_t)d->n_refs * sizeof(rsx_vertex_ref));
            if (!nr) { s_p1_n[P1S_V_RAWREFS]++; return; }
            s_p1_rc.vrefs = nr; s_p1_rc.vrefs_cap = d->n_refs;
        }
        rsx_vertex_fill_run_refs(s_p1_rc.vrefs, rv->ref0.vertex_id, rv->ref0.base_index, d->n_refs);
        refs = s_p1_rc.vrefs;
    } else refs = (const rsx_vertex_ref*)((const u8*)d + rv->o_refs);
    if (dc.n_refs != d->n_refs || memcmp(dc.refs, refs, (size_t)d->n_refs * sizeof(rsx_vertex_ref)) != 0) {
        s_p1_n[P1S_V_RAWREFS]++;
        return;
    }
    const u64 need = (u64)d->n_refs * used->stride;
    if (need > s_p1_rc.tmp_cap) {
        u8* nb = (u8*)realloc(s_p1_rc.tmp, (size_t)need);
        if (!nb) { s_p1_n[P1S_V_RAWCONV]++; return; }
        s_p1_rc.tmp = nb; s_p1_rc.tmp_cap = need;
    }
    if (!rsx_vertex_fetch_many(rp, refs, d->n_refs, s_p1_rc.tmp) || memcmp(s_p1_rc.tmp, dc.compact_verts, (size_t)need) != 0)
        s_p1_n[P1S_V_RAWCONV]++;
}
/* P1_VERIFY: the live fetch (dc, just made) against the record. */
static void p1_r_verify(const p1_draw* d, const rsx_vertex_layout_plan* used)
{
    s_p1_n[P1S_V_DRAWS]++;
    const int ok = dc.n_verts && dc.fetch_ok, rok = d->n_verts && d->fetch_ok;
    if (ok != rok || (ok && (dc.n_verts != d->n_verts || dc.n_refs != d->n_refs || dc.n_source_refs != d->n_source_refs ||
                             (u32)(dc.refs_remapped != 0) != d->refs_remapped || dc.n_cuts != d->n_cuts))) {
        s_p1_n[P1S_V_COUNTS]++;
        return;
    }
    if (!ok || !(d->flags & (P1_D_GP | P1_D_VERTS | P1_D_RAW))) return;
    if (used->mask != d->layout.mask || used->stride != d->layout.stride || (dc.raw == 2) != ((d->flags & P1_D_GP) != 0)) {
        s_p1_n[P1S_V_LAYOUT]++;
        return;
    }
    const u8* rec = (const u8*)d + d->o_verts;
    if (d->flags & P1_D_GP) {
        s_p1_n[P1S_V_GPN]++;
        const p1_gp* gb = (const p1_gp*)((const u8*)d + d->o_gp);
        int bad = gb->nc != dc.gp_nc || gb->total != dc.gp_total || gb->n_grp != dc.gp_n_grp || gb->n_const != dc.gp_n_const ||
                  memcmp(gb->c, dc.gp_c, (size_t)dc.gp_nc * 4u) != 0 || memcmp(&d->layout, &dc.layout, sizeof d->layout) != 0;
        for (u32 i = 0; !bad && i < dc.gp_n_grp; i++)
            bad = gb->grp_dst[i] != dc.gp_dst[i] || gb->grp_bytes[i] != dc.gp_bytes[i] ||
                  memcmp(rec + dc.gp_dst[i], dc.gp_src[i], dc.gp_bytes[i]) != 0;
        if (!bad && dc.gp_n_const)
            bad = gb->const_at != dc.gp_const_at || memcmp(rec + dc.gp_const_at, dc.gp_const, 16u * dc.gp_n_const) != 0;
        if (bad) s_p1_n[P1S_V_GPRAW]++;
    } else if (d->flags & P1_D_RAW) p1_r_verify_raw(d, used);   /* p1fix */
    else if (d->vbytes != dc.n_verts * used->stride || memcmp(dc.compact_verts, rec, d->vbytes) != 0)
        s_p1_n[P1S_V_VERTS]++;
    if (d->refs_remapped && (d->flags & P1_D_W2IDX)) {
        const u16* ib = (const u16*)((const u8*)d + d->o_occ);
        int bad = !dc.refs_remapped;
        if (!bad && dc.w2_idx) for (u32 k = 0; !bad && k < d->n_source_refs; k++) bad = dc.w2_ib[k] != ib[k] || dc.w2_lo != d->w2_lo;
        else for (u32 k = 0; !bad && k < d->n_source_refs; k++) bad = dc.ref_remap.occurrence_to_unique[k] != (u32)ib[k] - d->w2_lo;
        if (bad) s_p1_n[P1S_V_OCC]++;
    } else if (d->refs_remapped) {
        if (dc.w2_idx) w2_idx_materialize();
        if (memcmp(dc.ref_remap.occurrence_to_unique, (const u8*)d + d->o_occ, d->n_source_refs * 4u)) s_p1_n[P1S_V_OCC]++;
    }
    if (d->n_cuts && memcmp(dc.cuts, (const u8*)d + d->o_cuts, d->n_cuts * 4u)) s_p1_n[P1S_V_CUTS]++;
}
/* The draw's fetch, from its record (sink_end_impl). */
static void p1_r_fetch(const rsx_vertex_layout_plan* used)
{
    const p1_draw* d = s_p1_rc.cur;
    dc.p1_vsrc = NULL; dc.p1_img = NULL; dc.p1_gpd_va = 0; dc.p1_ibd_va = 0;   /* (ACUT: + p1_ibd_va) */
    if (!d || !(d->flags & P1_D_CAPTURED)) {   /* A thought it draws nothing: cannot happen (counted) */
        s_p1_n[P1S_NOTCAP]++;
        dc.fetch_ok = 0; dc.n_verts = 0;
        return;
    }
    if (s_p1_cfg.verify || (d->flags & P1_D_LIVE)) {
        /* From guest memory, as the serial walker does (A waits: nothing the guest can see has happened since A's
         * END, and nothing else runs the fetch's statics meanwhile). */
        t_p1_live = 1;
        gg2_fetch_hoisted(used, 1);
        if (!dc.n_source_refs) dc.n_source_refs = dc.n_verts;
        t_p1_live = 0;
        if (d->flags & P1_D_LIVE) return;
        p1_r_verify(d, used);
    }
    if (used->mask != d->layout.mask || used->stride != d->layout.stride) {
        s_p1_n[P1S_V_LAYOUT]++;
        dc.fetch_ok = 0; dc.n_verts = 0;
        return;
    }
    dc.fetch_ok = (int)d->fetch_ok;
    dc.n_verts = d->n_verts;
    dc.n_refs = d->n_refs;
    dc.n_source_refs = d->n_source_refs;
    dc.refs_remapped = (int)d->refs_remapped;
    dc.layout = d->layout;
    dc.n_cuts = 0;
    dc.w2_idx = 0;
    dc.raw = 0; dc.vx_pending = 0; dc.wk_vdefer = 0;
    if (!d->n_verts || !d->fetch_ok) return;
    if (!(d->flags & (P1_D_GP | P1_D_VERTS | P1_D_RAW))) {   /* A found it not drawable: so must the recorder (topology) */
        return;
    }
    if (d->refs_remapped) {
        if (!rsx_vertex_remap_reserve(&dc.ref_remap, d->n_source_refs)) { dc.fetch_ok = 0; return; }
        if (d->flags & P1_D_W2IDX) {
            dc.w2_idx = 1; dc.w2_lo = d->w2_lo; dc.w2_ib = (const u16*)((const u8*)d + d->o_occ);
            if (d->flags & P1_D_IBD) {   /* ACUT P1_IBDIRECT: bound where A wrote them (sink_end_impl: no gg2_icopy) */
                const u16* ring = (const u16*)(s_p1_gpd.map + d->ibd_off);
                if (s_p1_acut.ibd_verify) {   /* P1_IBD_VERIFY: the ring's bytes against the record's (today's) copy */
                    s_p1_in[P1I_V_N]++;
                    if (memcmp(ring, dc.w2_ib, (size_t)d->n_source_refs * 2u) != 0) s_p1_in[P1I_V_BAD]++;
                } else dc.w2_ib = ring;   /* (read only by a draw that does not take the W2 form: "drawn another way") */
                dc.p1_ibd_va = s_p1_gpd.va + d->ibd_off;
            }
        }
        else memcpy(dc.ref_remap.occurrence_to_unique, (const u8*)d + d->o_occ, d->n_source_refs * 4u);
    }
    if (d->n_cuts) {
        if (d->n_cuts > dc.cap_cuts) {
            u32* nc = (u32*)realloc(dc.cuts, (size_t)d->n_cuts * sizeof(u32));
            if (!nc) { dc.fetch_ok = 0; return; }
            dc.cuts = nc; dc.cap_cuts = d->n_cuts;
        }
        memcpy(dc.cuts, (const u8*)d + d->o_cuts, d->n_cuts * 4u);
        dc.n_cuts = d->n_cuts;
    }
    if (d->flags & P1_D_GP) {   /* pulled: A's image, the root constants from the record */
        const p1_gp* gb = (const p1_gp*)((const u8*)d + d->o_gp);
        dc.raw = 2;
        memcpy(dc.gp_c, gb->c, sizeof dc.gp_c);
        dc.gp_nc = gb->nc; dc.gp_total = gb->total;
        dc.gp_n_grp = 0; dc.gp_n_const = 0;
        dc.p1_img = (const u8*)d + d->o_verts;
        if (d->flags & P1_D_GPD) {   /* gpdirect: bound where A wrote it (gp_upload copies nothing) */
            if (d->gpc_end) p1_gpc_r_wait(d->gpc_end);   /* gpcopy: its copy jobs (and all before them) done first */
            dc.p1_gpd_va = s_p1_gpd.va + d->gpd_off;
            if (!(d->flags & P1_D_GPCPU)) dc.p1_img = NULL;
            else if (s_p1_cfg.verify) {   /* P1_VERIFY: the GPU ring's bytes against the record's copy (checked already) */
                const u8* gr = s_p1_gpd.map + d->gpd_off;
                const u8* rc = (const u8*)d + d->o_verts;
                int bad = 0;
                for (u32 i = 0; !bad && i < gb->n_grp && i < RSX_DSP_NUM_VERTEX_ATTR + 1u; i++)
                    bad = memcmp(gr + gb->grp_dst[i], rc + gb->grp_dst[i], (size_t)gb->grp_bytes[i] + 32u) != 0;
                if (!bad && gb->n_const) bad = memcmp(gr + gb->const_at, rc + gb->const_at, 16u * gb->n_const + 32u) != 0;
                s_p1_gn[P1G_V_N]++;
                if (bad) s_p1_gn[P1G_V_BAD]++;
            }
        }
    } else if (d->flags & P1_D_RAW) {   /* p1fix: A's raw spans; converted here as the serial fetch would */
        const p1_rv* rv = (const p1_rv*)((const u8*)d + d->o_rv);
        if (!p1_r_raw_plan(d, &dc.fetch_plan) || !d->n_refs || !reserve_refs(d->n_refs)) { dc.fetch_ok = 0; return; }
        if (rv->run) rsx_vertex_fill_run_refs(dc.refs, rv->ref0.vertex_id, rv->ref0.base_index, d->n_refs);
        else memcpy(dc.refs, (const u8*)d + rv->o_refs, (size_t)d->n_refs * sizeof(rsx_vertex_ref));
        dc.n_refs = d->n_refs;
        s_p1_n[P1S_R_RAW]++;
        if (!reserve_compact_vertices((u64)d->n_refs * d->layout.stride)) { dc.fetch_ok = 0; return; }
        if (p1_r_vdirect_ok(&d->layout)) {   /* W_VDIRECT: at the upload (sink_end_impl), from the record's bytes */
            dc.wk_vdefer = 1; s_wk_n[0]++;
            s_p1_n[P1S_R_DIRECT]++;
        } else {
            s_p1_n[P1S_R_STAGED]++;
            if (!gg2_vfetch(&dc.fetch_plan, dc.refs, dc.n_refs, dc.compact_verts)) { dc.fetch_ok = 0; return; }
        }
    } else dc.p1_vsrc = (const u8*)d + d->o_verts;
}

static void p1_r_draw(const p1_draw* d)
{
    if (d->fp_new) {   /* A's slot changed: the mirror follows */
        p1_fp_slot* s = &s_p1_rfp[d->fp_slot];
        if (d->fp_size + 16u > s->cap) {
            u8* nb = (u8*)realloc(s->bytes, d->fp_size + 16u);
            if (!nb) { s->valid = 0; goto draw; }
            s->bytes = nb; s->cap = d->fp_size + 16u;
        }
        memcpy(s->bytes, (const u8*)d + d->o_fp, d->fp_size);
        memset(s->bytes + d->fp_size, 0xFF, 16);
        s->loc = d->fp_loc; s->off = d->fp_off; s->size = d->fp_size; s->valid = 1;
    }
draw:
    if (s_p1_cfg.verify) {
        if (d->fp_kind == P1_FP_OK) {
            const p1_fp_slot* s = &s_p1_rfp[d->fp_slot];
            const u8* live = g.guest_ptr ? g.guest_ptr(g.guest_user, d->fp_loc, d->fp_off, d->fp_size) : NULL;
            if (!s->valid || s->size != d->fp_size || !live || memcmp(live, s->bytes, d->fp_size)) s_p1_n[P1S_V_FP]++;
        }
        const p1_cap* c = (const p1_cap*)((const u8*)d + d->o_caps);
        for (u32 i = 0; i < d->n_caps; i++) {
            if (!(c[i].flags & P1_CAP_DATA)) continue;
            const u8* live = g.guest_ptr ? g.guest_ptr(g.guest_user, c[i].loc, c[i].off, c[i].span) : NULL;
            if (!live || memcmp(live, (const u8*)d + c[i].o_data, c[i].span)) s_p1_n[P1S_V_TEXB]++;
        }
        if (g.ready) { s_p1_n[P1S_V_REGN]++; if (p1_regs_hash(&g.rsx) != d->rhash) s_p1_n[P1S_V_REGS]++; }
    }
    s_p1_rc.cur = d;
    s_p1_rc.used_caps = 0;
    if (g_ld_movie_mode) s_p1_n[P1S_MOVIE_WORDS]++;
    rsx_live_draw_method(d->method, d->arg);   /* the serial path: dispatch -> sink_end -> sink_end_impl */
    s_p1_rc.cur = NULL;
    if (d->n_caps) p1_r_keep_unused(d);
}
/* A logged packet: the W2_FIFO run on g.rsx as the serial packet path, else word by word (same register results). */
static void p1_r_packet(u32 h, u32 count, const u32* data)
{
    const u32 cls = (h >> 28) & 7u, type = (h >> 26) & 3u, method = h & 0xFFFFu;
    if (cls && g_w2_fifo_act && !g_w2_fifo_verify && w2_fifo_gates() && count <= 64u && w2_fifo_run(cls, type, method, count, data)) {
        g_w2_fifo_pk[cls]++; g_w2_fifo_words[cls] += count;
        return;
    }
    if (cls) s_p1_n[P1S_PKFB]++;
    const u32 step = type == 0 ? 4u : 0u;
    u32 m = method;
    for (u32 i = 0; i < count; i++, m += step) rsx_live_draw_method(m, data[i]);
}

static void p1_r_wait(void)
{
    const LONGLONG t0 = p1_tsc(), q0 = p1_qpc();
    const LONGLONG spin = s_p1_cfg.qpf * s_p1_cfg.spin_us / 1000000;
    while (__atomic_load_n(&s_p1_ring.pub, __ATOMIC_ACQUIRE) == s_p1_ring.rd) {
        if (p1_tsc() - t0 < spin) { _mm_pause(); _mm_pause(); _mm_pause(); _mm_pause(); continue; }
        InterlockedExchange(&s_p1_ring.r_sleep, 1);
        if (__atomic_load_n(&s_p1_ring.pub, __ATOMIC_SEQ_CST) != s_p1_ring.rd) { InterlockedExchange(&s_p1_ring.r_sleep, 0); break; }
        s_p1_n[P1S_R_SLEEPS]++;
        WaitForSingleObject(s_p1_ring.r_ev, 2);
        InterlockedExchange(&s_p1_ring.r_sleep, 0);
    }
    s_p1_n[P1S_R_IDLE_Q] += p1_qpc() - q0;
}
/* The recorder: off A's physical core (P1_PIN, default), or on one LP (P1_PIN_LP). p1k2: the plan's core when it made
 * one (K=2, P1_PIN=2, P1_PIN_LPS). */
static void p1_r_pin_mask(int r)
{
    DWORD_PTR pm = 0, sm = 0;
    if (s_p1_cfg.pin_lp >= 0 && s_p1_cfg.pin_lp < 64 && s_p1_cfg.k == 1) {
        const DWORD_PTR m = (DWORD_PTR)1 << s_p1_cfg.pin_lp;
        if (SetThreadAffinityMask(GetCurrentThread(), m)) fprintf(stderr, "[p1] recorder on LP %d%c", s_p1_cfg.pin_lp, 10);
        return;
    }
    if (r >= 0 && r < P1_KMAX && s_p1_cfg.r_mask[r]) {
        if (SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)s_p1_cfg.r_mask[r]))
            fprintf(stderr, "[p1] recorder %d affinity 0x%llX (p1k2 plan)%c", r, (unsigned long long)s_p1_cfg.r_mask[r], 10);
        return;
    }
    if (!s_p1_cfg.pin || !s_p1_cfg.a_core || !GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm)) return;
    const DWORD_PTR want = pm & ~(DWORD_PTR)s_p1_cfg.a_core;
    if (want && SetThreadAffinityMask(GetCurrentThread(), want))
        fprintf(stderr, "[p1] recorder %d affinity 0x%llX (A's core 0x%llX left out)%c", r, (unsigned long long)want,
                (unsigned long long)s_p1_cfg.a_core, 10);
}
static void p1_r_pin(void) { p1_r_pin_mask(0); }

/* p1k2: the LPs (group 0) that pinned threads of this process use: a thread with 1-2 selected CPU sets or a 1-2 LP
 * affinity (host_pin.c's walker / PPU / SPU lanes / kernel, NRI helpers). The calling thread (A) is left out. */
static KAFFINITY p1_busy_lps(int* n_pinned)
{
    KAFFINITY busy = 0;
    *n_pinned = 0;
    HANDLE proc = GetCurrentProcess();
    ULONG len = 0;
    GetSystemCpuSetInformation(NULL, 0, &len, proc, 0);
    u8* cs = len ? (u8*)malloc(len) : NULL;
    ULONG ids[256]; int lps[256]; int nid = 0;
    if (cs && GetSystemCpuSetInformation((PSYSTEM_CPU_SET_INFORMATION)cs, len, &len, proc, 0)) {
        for (ULONG at = 0; at < len;) {
            const SYSTEM_CPU_SET_INFORMATION* e = (const SYSTEM_CPU_SET_INFORMATION*)(cs + at);
            if (!e->Size) break;
            if (e->Type == CpuSetInformation && e->CpuSet.Group == 0 && e->CpuSet.LogicalProcessorIndex < 64 && nid < 256) {
                ids[nid] = e->CpuSet.Id; lps[nid] = e->CpuSet.LogicalProcessorIndex; nid++;
            }
            at += e->Size;
        }
    }
    free(cs);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    THREADENTRY32 te;
    memset(&te, 0, sizeof te);
    te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE h = OpenThread(THREAD_QUERY_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        KAFFINITY m = 0;
        ULONG sets[4], ns = 0;
        if (GetThreadSelectedCpuSets(h, sets, 4, &ns) && ns >= 1 && ns <= 2)
            for (ULONG i = 0; i < ns; i++)
                for (int j = 0; j < nid; j++) if (ids[j] == sets[i]) m |= (KAFFINITY)1 << lps[j];
        GROUP_AFFINITY ga;
        memset(&ga, 0, sizeof ga);
        if (!m && GetThreadGroupAffinity(h, &ga) && ga.Group == 0 && ga.Mask && __builtin_popcountll((unsigned long long)ga.Mask) <= 2)
            m = ga.Mask;
        CloseHandle(h);
        if (m) { busy |= m; (*n_pinned)++; }
    }
    CloseHandle(snap);
    return busy;
}
/* p1k2: each recorder's physical core (both its LPs): free of A, of every pinned thread and of the other recorder; A's
 * L3 first. Too few free cores: what is left (not A's core, not a busy core), else every LP but A's core (counted in
 * the line). P1_PIN_LPS=a,b: LP a / b. On A, at the first start (the lanes are placed by then). */
static void p1_pin_plan(void)
{
    const int plan = s_p1_cfg.pin && (s_p1_cfg.k > 1 || s_p1_cfg.pin == 2);
    DWORD_PTR pm = 0, sm = 0;
    if (plan && GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm) && pm) {
        int npin = 0;
        const KAFFINITY busy = p1_busy_lps(&npin) | s_p1_cfg.a_core;
        KAFFINITY core[64], l3a = 0, taken = 0;
        int nc = 0;
        DWORD len = 0;
        GetLogicalProcessorInformationEx(RelationAll, NULL, &len);
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* buf = len ? (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)malloc(len) : NULL;
        if (buf && GetLogicalProcessorInformationEx(RelationAll, buf, &len)) {
            for (DWORD at = 0; at < len;) {
                const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* e = (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)((const u8*)buf + at);
                if (!e->Size) break;
                if (e->Relationship == RelationProcessorCore && e->Processor.GroupMask[0].Group == 0 && nc < 64) {
                    const KAFFINITY m = e->Processor.GroupMask[0].Mask & (KAFFINITY)pm;
                    if (m) core[nc++] = m;
                } else if (e->Relationship == RelationCache && e->Cache.Level == 3 && e->Cache.GroupMask.Group == 0 &&
                           (e->Cache.GroupMask.Mask & s_p1_cfg.a_core))
                    l3a = e->Cache.GroupMask.Mask;
                at += e->Size;
            }
        }
        free(buf);
        int r = 0;
        for (int pass = 0; pass < 2; pass++)
            for (int c = 0; c < nc && r < s_p1_cfg.k; c++) {
                const KAFFINITY m = core[c];
                const int in_l3 = (m & l3a) != 0;
                if ((m & (busy | taken)) || (pass == 0) != in_l3) continue;
                s_p1_cfg.r_mask[r++] = m;
                taken |= m;
            }
        const int free_cores = r;
        for (; r < s_p1_cfg.k; r++) {
            KAFFINITY m = (KAFFINITY)pm & ~busy & ~taken;
            if (!m) m = (KAFFINITY)pm & ~s_p1_cfg.a_core;
            s_p1_cfg.r_mask[r] = m;
        }
        fprintf(stderr, "[p1] p1k2 pin plan: %d pinned threads, busy LPs 0x%llX (A's core 0x%llX), A's L3 0x%llX, %d core(s) "
                        "found free for %d recorder(s)%s: 0x%llX 0x%llX%c",
                npin, (unsigned long long)busy, (unsigned long long)s_p1_cfg.a_core, (unsigned long long)l3a, free_cores,
                s_p1_cfg.k, free_cores < s_p1_cfg.k ? " (FALLBACK for the rest: any LP not busy, else not A's core)" : "",
                (unsigned long long)s_p1_cfg.r_mask[0], (unsigned long long)(s_p1_cfg.k > 1 ? s_p1_cfg.r_mask[1] : 0), 10);
    }
    for (int r = 0; r < P1_KMAX; r++)
        if (s_p1_cfg.pin_lps[r] >= 0 && s_p1_cfg.pin_lps[r] < 64) s_p1_cfg.r_mask[r] = (KAFFINITY)1 << s_p1_cfg.pin_lps[r];
}

/* p1k2 (3c): A's register snapshot at a chunk's start against the recorder's registers now: the registers at the end of
 * the chunk before (K=2: the chunk the other recorder translated). Must be equal. */
static void p1_r_snap(const u8* h)
{
    s_p1_n[P1S_V_SNAPN]++;
    if (!g.ready) return;
    const u32* hd = (const u32*)(h + 16);
    const u32* regs = (const u32*)(h + P1_SNAP_HEAD);
    const u32* vp = regs + RSX_DSP_NUM_REGS;
    const int r_bad = memcmp(g.rsx.regs, regs, sizeof g.rsx.regs) != 0;
    const int v_bad = memcmp(g.rsx.vp, vp, sizeof g.rsx.vp) != 0;
    const int b_bad = (g.rsx.in_begin_end != 0) != (hd[1] != 0);
    if (!r_bad && !v_bad && !b_bad) return;
    s_p1_n[P1S_V_SNAP]++;
    static int said;
    if (said >= 8) return;
    said++;
    u32 first = ~0u;
    for (u32 i = 0; r_bad && i < RSX_DSP_NUM_REGS; i++) if (g.rsx.regs[i] != regs[i]) { first = i; break; }
    fprintf(stderr, "[p1k] SNAPSHOT MISMATCH at chunk %u: regs %d (first method 0x%X: recorder 0x%08X, A 0x%08X), vp %d, "
                    "begin/end %d, frame %u%c", hd[0], r_bad, first == ~0u ? 0u : first * 4u,
            first == ~0u ? 0u : g.rsx.regs[first], first == ~0u ? 0u : regs[first], v_bad, b_bad, g_ld_frames, 10);
}
/* p1k2 (3b) P1_DIR: current_surface's key from the DRAW record (A's), P1_DIR_VERIFY: against the recorder's own. */
static int p1_r_dir_key(const rsx_dsp_surface* sf, u32* key)
{
    const p1_draw* d = s_p1_rc.cur;
    if (!s_p1_cfg.dir || !d || !d->dir_on) return 0;
    memcpy(key, d->dir, sizeof d->dir);
    s_p1_n[P1S_DIR_USED]++;
    if (s_p1_cfg.dir_verify) {
        const u32 mine[6] = { sf->color_location[0], sf->color_offset[0], ld_surface_key_pitch(sf, 0), sf->clip_w, sf->clip_h,
                              sf->color_format };
        s_p1_n[P1S_V_DIRN]++;
        if (memcmp(mine, key, sizeof mine) != 0) {
            s_p1_n[P1S_V_DIR]++;
            static int said;
            if (said++ < 8)
                fprintf(stderr, "[p1k] DIR MISMATCH frame %u: A %u:0x%X pitch %u %ux%u fmt %u, recorder %u:0x%X pitch %u %ux%u fmt %u%c",
                        g_ld_frames, key[0], key[1], key[2], key[3], key[4], key[5], mine[0], mine[1], mine[2], mine[3], mine[4],
                        mine[5], 10);
        }
    }
    return 1;
}

/* p1k2 (3c) P1_CL: a chunk's commands go to the queue at its end (the next chunk records into a new list from the
 * present pair's chunk allocators: OCCL=2's ld_flush_async without the queries). Skipped (counted): the chunk ended at a
 * flip (the present submitted it) or at P1's stop, no device, no second present pair, LD_FLOOR_DEFER holds parked
 * lists (they must reach the GPU first: the next flush), movie mode owning the list, a host wait, no allocator left. */
#define P1_CL_NALLOC 256
static ID3D12CommandAllocator* s_p1_cl_alloc[2][P1_CL_NALLOC];
static int s_p1_cl_used[2];
static void p1_cl_pair_reset(int pair)
{
    for (int k = 0; k < s_p1_cl_used[pair]; k++) s_p1_cl_alloc[pair][k]->lpVtbl->Reset(s_p1_cl_alloc[pair][k]);
    s_p1_cl_used[pair] = 0;
}
static void p1_cl_sync_reset(void)   /* ld_flush's full wait: every chunk allocator is free; the list back to its pair's */
{
    if (!s_async_present || (!s_p1_cl_used[0] && !s_p1_cl_used[1])) return;
    g.alloc = s_async_alloc[s_async_ci];
    p1_cl_pair_reset(0);
    p1_cl_pair_reset(1);
}
static void p1_r_chunk_submit(const p1_ck_t* c)
{
    int why = -1;
    if (c->why == P1_PUB_FLIP) why = P1_SUB_FLIP;
    else if (c->why == P1_PUB_STOP) why = P1_SUB_STOP;
    else if (!g.ready || !g.list || !g.queue) why = P1_SUB_NOTREADY;
    else if (!s_async_present) why = P1_SUB_NOASYNC;
    else if (s_fd.n) why = P1_SUB_FD;
    else if (g_ld_movie_mode && !ld_movie_composite_ui_enabled()) why = P1_SUB_MOVIE;
    else if (g_ld_host_waiting) why = P1_SUB_HOST;
    const int pr = s_async_ci;
    ID3D12CommandAllocator* a = NULL;
    if (why < 0) {
        if (s_p1_cl_used[pr] >= P1_CL_NALLOC) why = P1_SUB_ALLOC;
        else {
            a = s_p1_cl_alloc[pr][s_p1_cl_used[pr]];
            if (!a && FAILED(g.dev->lpVtbl->CreateCommandAllocator(g.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                                   &IID_ID3D12CommandAllocator, (void**)&a))) { a = NULL; why = P1_SUB_ALLOC; }
            else s_p1_cl_alloc[pr][s_p1_cl_used[pr]] = a;
        }
    }
    if (why >= 0) { s_p1_n[P1S_SUB_SKIP + why]++; return; }
    ld_vx_join();
    ld_oc_flush_hook(0);
    const HRESULT hr = LD_CL0(Close);
    if (FAILED(hr)) {
        fprintf(stderr, "[d3d-fail] P1 chunk submit: command-list Close hr=0x%08lX frame=%u%c", (unsigned long)hr, g_ld_frames, 10);
        g.ready = 0;
        return;
    }
    ID3D12CommandList* lists[] = {(ID3D12CommandList*)g.list};
    g.queue->lpVtbl->ExecuteCommandLists(g.queue, 1, lists);
    const u64 v = ++g.fence_value;
    g.queue->lpVtbl->Signal(g.queue, g.fence, v);
    if (g_p1_gpd_on) p1_gpd_signaled(v);   /* gpdirect: this chunk's images retire at v */
    s_p1_cl_used[pr]++;
    g.alloc = a;
    LD_CL(Reset, g.alloc, NULL); ld_rec_list_reset();
    s_p1_n[P1S_ECL]++;
    if (c->t_cut) s_p1_n[P1S_ECL_LAG_T] += p1_tsc() - c->t_cut;
}

/* A DRAW record (in the ring, or ACUT S3: in a capture worker's ring). */
static void p1_r_drawrec(const p1_draw* d)
{
    p1_r_draw(d);
    /* gpdirect: recorded (or dropped) now; its image is free once the next Signal's fence passes. Not before: a
     * flush inside this draw (a ring recycle) signals a list without it. */
    /* gpcopy (review): a draw the recorder dropped never reached p1_r_fetch's wait; its region must not be
     * retired (and handed to a later image) while a worker may still write it. Free when already done. */
    if ((d->flags & P1_D_GPD) && d->gpc_end) p1_gpc_r_wait(d->gpc_end);
    if (d->flags & (P1_D_GPD | P1_D_IBD)) {   /* ACUT P1_IBDIRECT: its indices retire the same way (the later end) */
        if (__builtin_expect(s_acw.on, 0)) { p1_gsub_r_done(d); return; }   /* ACUT S3: its sub-ring's */
        const u64 e1 = (d->flags & P1_D_GPD) ? d->gpd_end : 0u, e2 = (d->flags & P1_D_IBD) ? d->ibd_end : 0u;
        __atomic_store_n(&s_p1_gpd.r_done, e1 > e2 ? e1 : e2, __ATOMIC_RELEASE);
    }
}
/* EDGE_TWIN counts reports on the recorder: the words ld_oc_method reads go through rsx_live_draw_method. */
static inline int p1_r_oc_word(u32 mm) { const u32 c = mm & 0x1FFCu; return c == 0x17C8u || c == 0x17CCu || c == 0x1800u; }
/* One record from the ring (both loops). */
static void p1_r_record(const p1_hdr* h)
{
    const u32* a = (const u32*)((const u8*)h + 16);
    switch (h->op) {
    case P1_OP_MB: {
        const p1_mb* mb = (const p1_mb*)h;
        const u32* w = (const u32*)((const u8*)h + P1_MB_HEAD);
        const int movie = g_ld_movie_mode != 0;
        if (__builtin_expect(s_dsp_batch < 0, 0)) ld_dsp_batch_init();
        if (s_dsp_batch > 0 && !g_w2_fifo_verify && ld_dsp_batch_gates() && (s_oc.on == 0 || s_oc.tw_only)) {
            const int oc = s_oc.on > 0;
            const int fbuf = g_w2_fifo_act != 0;
            for (u32 i = 0; i < mb->n; ) {
                const u32 mm = w[2 * i], aa = w[2 * i + 1];
                if (mm & 0x80000000u) {
                    const u32 cls = (mm >> 28) & 7u, type = (mm >> 26) & 3u, method = mm & 0xFFFFu;
                    const u32* data = w + 2 * i + 2;
                    if (oc && ld_oc_range_hit(type, method, aa)) p1_r_packet(mm, aa, data);
                    else if (cls && fbuf && aa <= 64u && w2_fifo_run(cls, type, method, aa, data)) {
                        g_w2_fifo_pk[cls]++; g_w2_fifo_words[cls] += aa;
                    } else {
                        if (cls) s_p1_n[P1S_PKFB]++;
                        if (__builtin_expect(s_dsp_batch_v, 0)) ld_dsp_batch_verify_burst(type, method, aa, data);
                        else rsx_dispatch_w2_burst(&g.rsx, type, method, aa, data, &g.ready);
                        s_dspb_pk++; s_dspb_words += aa;
                    }
                    i += 1u + (aa + 1u) / 2u;
                    if (!g.ready) break;
                    continue;
                }
                u32 np = mb->n - i;
                if (oc) {
                    if (p1_r_oc_word(mm)) { rsx_live_draw_method(mm, aa); i++; if (!g.ready) break; continue; }
                    u32 k = 1;
                    while (k < np && !(w[2 * (i + k)] & 0x80000000u) && !p1_r_oc_word(w[2 * (i + k)])) k++;
                    np = k;
                }
                const u32 done = __builtin_expect(s_dsp_batch_v, 0)
                    ? ld_dsp_batch_verify_pairs(w + 2 * i, np)
                    : rsx_dispatch_w2_pairs(&g.rsx, w + 2 * i, np, &g.ready);
                s_dspb_pairs += done; s_dspb_words += done;
                i += done;
                if (!g.ready) break;
            }
            break;
        }
        for (u32 i = 0; i < mb->n; ) {
            const u32 mm = w[2 * i], aa = w[2 * i + 1];
            if (mm & 0x80000000u) { p1_r_packet(mm, aa, w + 2 * i + 2); i += 1u + (aa + 1u) / 2u; continue; }
            rsx_live_draw_method(mm, aa);
            i++;
        }
        if (movie) s_p1_n[P1S_MOVIE_WORDS] += mb->n;
        break;
    }
    case P1_OP_DRAW: p1_r_drawrec((const p1_draw*)h); break;   /* (ACUT S3: the body is p1_r_drawrec now) */
    case P1_OP_DRAWREF: p1_r_dref((const p1_dref*)h); break;   /* ACUT S3: the worker's record of this draw (rsx_acut.inc) */
    case P1_OP_PRESENT:
        rsx_live_draw_present(a[0]);   /* (role R: today's present) */
        InterlockedIncrement(&s_p1_ring.presents_r);
        break;
    case P1_OP_FLIPW:
        rsx_live_draw_method(a[0], a[1]);   /* sink_flip presents (or not: movie mode), as serial */
        InterlockedIncrement(&s_p1_ring.presents_r);
        break;
    case P1_OP_BLIT:
        s_p1_rc.blit_result = rsx_live_draw_blit(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
        break;
    case P1_OP_RESOLVE:
        s_p1_rc.resolve_ok = rsx_live_draw_resolve_blit(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
        break;
    case P1_OP_NOTE_RESOLVE: if (!s_p1_rc.resolve_ok) rsx_live_draw_note_resolve(a[0], a[1], a[2], a[3]); break;
    case P1_OP_FLUSH: rsx_live_draw_flush(); break;
    case P1_OP_SNAP: p1_r_snap((const u8*)h); break;   /* p1k2 */
    case P1_OP_TWIN: s_oc.tw_tag = a[0]; break;   /* EDGE_TWIN */
    default: break;   /* PAD */
    }
}
/* After a record: the release position, the sampled chunk lag, A's wake. */
static void p1_r_after(u64 rd)
{
    __atomic_store_n(&s_p1_ring.rel, rd, __ATOMIC_SEQ_CST);
    { const LONGLONG lt = __atomic_load_n(&s_p1_ring.lag_t0, __ATOMIC_ACQUIRE);
      if (lt && rd >= s_p1_ring.lag_pos) {
          s_p1_n[P1S_LAG_T] += p1_tsc() - lt; s_p1_n[P1S_LAG_N]++;
          __atomic_store_n(&s_p1_ring.lag_t0, 0, __ATOMIC_RELEASE);
      } }
    if (__atomic_load_n(&s_p1_ring.a_wait, __ATOMIC_SEQ_CST)) SetEvent(s_p1_ring.a_ev);
}

/* p1k2: a chunk recorder's wait (spin P1_SPIN_US, then sleep on its own event, 2 ms at most), its time in n[ctr]. */
#define P1_R_WAIT_UNTIL(me, ctr, cond)                                                              \
    do {                                                                                            \
        if (!(cond)) {                                                                              \
            const LONGLONG t0_ = p1_tsc(), q0_ = p1_qpc();                                          \
            const LONGLONG spin_ = s_p1_cfg.qpf * s_p1_cfg.spin_us / 1000000;                        \
            while (!(cond)) {                                                                       \
                if (p1_tsc() - t0_ < spin_) { _mm_pause(); _mm_pause(); _mm_pause(); _mm_pause(); continue; } \
                InterlockedExchange(&(me)->sleep, 1);                                               \
                if (cond) { InterlockedExchange(&(me)->sleep, 0); break; }                          \
                (me)->n[P1R_SLEEPS]++;                                                              \
                WaitForSingleObject((me)->ev, 2);                                                   \
                InterlockedExchange(&(me)->sleep, 0);                                               \
            }                                                                                       \
            (me)->n[ctr] += p1_qpc() - q0_;                                                         \
        }                                                                                           \
    } while (0)
/* The baton taken (every chunk before n is translated and submitted): the TL values and the pipeline queue's producer
 * come to this recorder. */
static void p1_r_take(p1_rec_t* me)
{
    p1_tl_move(me->id);
    if (s_oc.tw_only) s_oc.tid = me->tid;   /* EDGE_TWIN: the queries' thread */
    if (s_dq.producer != me->tid) { s_dq.producer = me->tid; s_p1_n[P1S_PROD_HAND]++; }
}
/* p1k2: chunk recorder r: chunks r, r + K, r + 2K, ... in order; each once the baton reaches it. */
static DWORD p1_r_main_ck(int r)
{
    p1_rec_t* me = &s_p1_rec[r];
    p1_r_pin_mask(r);
    if (s_p1_cfg.prio_r)
        SetThreadPriority(GetCurrentThread(), s_p1_cfg.prio_r >= 2 ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_ABOVE_NORMAL);
    if (s_p1_cfg.tls) p1_tl_bind_all(r);
    const u64 K = (u64)s_p1_cfg.k;
    for (u64 n = (u64)r;; n += K) {
        P1_R_WAIT_UNTIL(me, P1R_IDLE_Q, __atomic_load_n(&s_p1_cks.head, __ATOMIC_ACQUIRE) > n);
        P1_R_WAIT_UNTIL(me, P1R_BATON_Q, __atomic_load_n(&s_p1_cks.baton, __ATOMIC_ACQUIRE) == n);
        p1_r_take(me);
        const p1_ck_t* c = &s_p1_ck[n % P1_CK_N];
        u64 rd = c->start;
        for (;;) {
            const u64 p = __atomic_load_n(&s_p1_ring.pub, __ATOMIC_SEQ_CST);
            const LONG cl = __atomic_load_n(&c->closed, __ATOMIC_SEQ_CST);   /* after pub: a pub past the end means closed */
            const u64 lim = cl ? c->end : p;
            if (rd < lim) {
                const p1_hdr* h = (const p1_hdr*)(s_p1_ring.buf + (rd & s_p1_ring.mask));
                p1_r_record(h);
                rd += h->size;
                p1_r_after(rd);
                continue;
            }
            if (cl) break;
            P1_R_WAIT_UNTIL(me, P1R_IDLE_Q, __atomic_load_n(&s_p1_ring.pub, __ATOMIC_SEQ_CST) != p ||
                                            __atomic_load_n(&c->closed, __ATOMIC_SEQ_CST));
        }
        if (s_p1_cfg.cl) p1_r_chunk_submit(c);
        me->n[P1R_CHUNKS]++;
        __atomic_store_n(&s_p1_cks.baton, n + 1u, __ATOMIC_SEQ_CST);
        if (K > 1) p1_r_wake((int)((n + 1u) % K));
        if (__atomic_load_n(&s_p1_ring.a_wait, __ATOMIC_SEQ_CST)) SetEvent(s_p1_ring.a_ev);
    }
    return 0;
}
static DWORD WINAPI p1_r_main(void* arg)
{
    t_p1_role = P1_ROLE_R;
    t_ld_ht_thread = 1;   /* the graphics thread (LD_HITCH_MS, build_pso's role) */
    if (s_p1_cfg.ck) return p1_r_main_ck((int)(intptr_t)arg);   /* p1k2 */
    p1_r_pin();
    if (s_p1_cfg.prio_r)
        SetThreadPriority(GetCurrentThread(), s_p1_cfg.prio_r >= 2 ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_ABOVE_NORMAL);
    if (s_p1_cfg.tls) p1_tl_bind_all(0);   /* p1k2 P1_TLS */
    for (;;) {
        if (__atomic_load_n(&s_p1_ring.pub, __ATOMIC_ACQUIRE) == s_p1_ring.rd) { p1_r_wait(); continue; }
        const p1_hdr* h = (const p1_hdr*)(s_p1_ring.buf + (s_p1_ring.rd & s_p1_ring.mask));
        p1_r_record(h);
        s_p1_ring.rd += h->size;
        p1_r_after(s_p1_ring.rd);
    }
    return 0;
}

/* ------------------------------------------------------------------ [p1] */

static void p1_stats_window(void)
{
    static long long last[P1S_N];
    long long v[P1S_N];
    const int aw = s_acw.on ? s_acw.k : 0;   /* ACUT S3: the workers' copies of the capture's counters added in */
    for (int i = 0; i < P1S_N; i++) {
        long long x = s_p1_n[i];
        if ((i < P1S_T_FETCH || i > P1S_T_PUB) && i != P1S_T_RAW)   /* (A's timers stay A's: [acut] has the workers') */
            for (int k = 0; k < aw; k++) x += s_acw_w[k].n[i];
        v[i] = x - last[i]; last[i] = x;
    }
    static LONGLONG lq, lt;
    const LONGLONG nq = p1_qpc(), nt = p1_tsc();
    long long wall_ms = 0;
    if (lq && nq > lq && s_p1_cfg.qpc_f) {
        wall_ms = (nq - lq) * 1000 / s_p1_cfg.qpc_f;
        if (nt > lt) s_p1_cfg.qpf = (LONGLONG)((double)(nt - lt) * (double)s_p1_cfg.qpc_f / (double)(nq - lq));
    }
    lq = nq; lt = nt;
    static LONG lfa;
    const LONG fa = s_p1_ring.presents_a;
    long long frames = (long long)(fa - lfa);
    if (frames < 0) frames = fa;   /* (restarted) */
    lfa = fa;
    const double pf = frames > 0 ? 1.0 / (double)frames : 0.0;
    /* p1k2: the chunk recorders' own counters (recorder 0's idle + baton wait stands in for the step-2 idle) */
    static long long rlast[P1_KMAX][P1R_N];
    long long rv[P1_KMAX][P1R_N];
    for (int r = 0; r < P1_KMAX; r++)
        for (int i = 0; i < P1R_N; i++) { const long long x = s_p1_rec[r].n[i]; rv[r][i] = x - rlast[r][i]; rlast[r][i] = x; }
    if (s_p1_cfg.ck) v[P1S_R_IDLE_Q] += rv[0][P1R_IDLE_Q] + rv[0][P1R_BATON_Q];
    const long long r_idle_ms = s_p1_cfg.qpc_f ? v[P1S_R_IDLE_Q] * 1000 / s_p1_cfg.qpc_f : 0;
    const long long r_busy_ms = g_ld_p1_on && wall_ms > r_idle_ms ? wall_ms - r_idle_ms : 0;
    const double mb = 1.0 / 1048576.0;
    if (s_p1_cfg.ab) {
        fprintf(stderr, "[draws] per 5s: p1 window %s%c", s_p1_cfg.want ? "ON" : "OFF", 10);
        s_p1_cfg.want = !s_p1_cfg.want;
    }
    fprintf(stderr, "[p1] per 5s: %s, A frames %lld; A ms/frame: capture %.3f (fetch %.3f, copy %.3f, tex/ww %.3f, fp %.3f, "
                    "record %.3f), packets %.3f, publish %.3f; A waits ms (n): ring %.1f (%lld) depth %.1f (%lld) drain %.1f "
                    "(%lld); recorder busy %lld ms idle %lld ms, sleeps %lld wakes %lld; chunks/frame %.1f, draws/chunk %.0f, "
                    "chunk done lag %.3f ms; words %lld (packets %lld, %lld words), draws %lld (captured %lld, live %lld, sync %lld), "
                    "ring %.1f MB (verts %.1f, gp %lld draws %.1f MB, tex %.1f MB/%lld, fp %.2f MB/%lld, vtex %.1f)%c",
            g_ld_p1_on ? "on" : "off", frames, p1_ms(v[P1S_T_CAP]) * pf, p1_ms(v[P1S_T_FETCH]) * pf, p1_ms(v[P1S_T_COPY]) * pf,
            p1_ms(v[P1S_T_TEX]) * pf, p1_ms(v[P1S_T_FP]) * pf, p1_ms(v[P1S_T_REC]) * pf, p1_ms(v[P1S_T_PK]) * pf,
            p1_ms(v[P1S_T_PUB]) * pf, p1_ms(v[P1S_W_RING_T]), v[P1S_W_RING_N], p1_ms(v[P1S_W_DEPTH_T]), v[P1S_W_DEPTH_N],
            p1_ms(v[P1S_W_DRAIN_T]), v[P1S_W_DRAIN_N], r_busy_ms, r_idle_ms, v[P1S_R_SLEEPS], v[P1S_WAKES],
            (double)v[P1S_PUBS] * pf, v[P1S_PUBS] ? (double)v[P1S_PUB_DRAWS] / (double)v[P1S_PUBS] : 0.0,
            v[P1S_LAG_N] ? p1_ms(v[P1S_LAG_T]) / (double)v[P1S_LAG_N] : 0.0, v[P1S_WORDS], v[P1S_PK], v[P1S_PK_WORDS],
            v[P1S_DRAWS], v[P1S_CAPTURED], v[P1S_LIVE], v[P1S_SYNC], (double)v[P1S_BYTES] * mb, (double)v[P1S_VBYTES] * mb,
            v[P1S_GP], (double)v[P1S_GPBYTES] * mb, (double)v[P1S_TEX_BYTES] * mb, v[P1S_TEX_SENT], (double)v[P1S_FP_BYTES] * mb,
            v[P1S_FP_SENT], (double)v[P1S_VTEX_BYTES] * mb, 10);
    fprintf(stderr, "[p1] fallbacks per 5s: live/sync draws by cause: inline %lld, too big %lld, texture %lld, record %lld; "
                    "blits %lld (A drained for the answer %lld, kept %lld), flushes %lld, flips %lld, window pumps %lld; "
                    "recorder: guest reads outside the capture %lld (outside a draw %lld), probes %lld, late tex %lld "
                    "(stale %lld), kept %lld, binds without a capture %lld, draws without a capture %lld, pulled fallbacks "
                    "%lld, packet fallbacks %lld, words in movie mode %lld, LD_SURF_GUEST_NEWER skipped %lld; W2 index draws "
                    "%lld; starts %lld stops %lld%c",
            v[P1S_LIVE_WHY + P1_LIVE_INLINE], v[P1S_LIVE_WHY + P1_LIVE_BIG], v[P1S_LIVE_WHY + P1_LIVE_TEX],
            v[P1S_LIVE_WHY + P1_LIVE_REC], v[P1S_BLITS], v[P1S_BLIT_DRAIN], v[P1S_BLIT_KEPT], v[P1S_FLUSHES], v[P1S_FLIPS],
            v[P1S_A_PUMPS], v[P1S_MISS], v[P1S_OUTSIDE], v[P1S_PROBE], v[P1S_LATE], v[P1S_STALE], v[P1S_KEPT], v[P1S_TEXN],
            v[P1S_NOTCAP], v[P1S_GP_FB], v[P1S_PKFB], v[P1S_MOVIE_WORDS], s_p1_sgn_skip, v[P1S_W2IDX], v[P1S_STARTS],
            v[P1S_STOPS], 10);
    /* p1fix: the raw / inline captures, the chunk cuts by reason, what no longer publishes, A's position refreshes */
    fprintf(stderr, "[p1x] per 5s: per frame: raw draws %.0f (%.2f MB spans in %.0f merged spans, refs %.2f MB, runs %.0f), "
                    "inline %.0f (%.3f MB), A converted %.0f (%.2f MB float4), gp %.0f; recorder: raw %lld (direct %lld, staged "
                    "%lld); A ms/frame: raw plan %.3f; chunks/frame %.1f by reason: draws %.1f log-KB %.1f flip %.1f pass %.1f "
                    "wait %.1f label %.1f other %.1f; bulk %.1f MB/frame not counted as log; labels etc. not published %.0f/frame; "
                    "A read the recorder's position %lld times%c",
            (double)v[P1S_RAW] * pf, (double)v[P1S_RAWBYTES] * mb * pf, (double)v[P1S_SEGS] * pf, (double)v[P1S_REFBYTES] * mb * pf,
            (double)v[P1S_RAWRUN] * pf, (double)v[P1S_INL] * pf, (double)v[P1S_INLBYTES] * mb * pf, (double)v[P1S_CONV] * pf,
            (double)v[P1S_VBYTES] * mb * pf, (double)v[P1S_GP] * pf, v[P1S_R_RAW], v[P1S_R_DIRECT], v[P1S_R_STAGED],
            p1_ms(v[P1S_T_RAW]) * pf, (double)v[P1S_PUBS] * pf, (double)v[P1S_PUB_WHY + P1_PUB_DRAWS] * pf,
            (double)v[P1S_PUB_WHY + P1_PUB_KB] * pf, (double)v[P1S_PUB_WHY + P1_PUB_FLIP] * pf,
            (double)v[P1S_PUB_WHY + P1_PUB_PASS] * pf, (double)v[P1S_PUB_WHY + P1_PUB_WAIT] * pf,
            (double)v[P1S_PUB_WHY + P1_PUB_SYNC] * pf,
            (double)(v[P1S_PUB_WHY + P1_PUB_STOP] + v[P1S_PUB_WHY + P1_PUB_OTHER]) * pf, (double)v[P1S_PUB_BULK] * mb * pf,
            (double)(s_p1_cfg.pub_sync || s_p1_cfg.verify ? 0 : v[P1S_SYNCPTS]) * pf, v[P1S_REL_READS], 10);
    if (s_p1_gpd.req) {   /* gpdirect */
        static long long gl[P1G_N];
        long long gv[P1G_N];
        for (int i = 0; i < P1G_N; i++) {
            long long x = s_p1_gn[i];
            for (int k = 0; k < aw; k++) x += s_acw_w[k].gn[i];   /* ACUT S3 */
            gv[i] = x - gl[i]; gl[i] = x;
        }
        long long hw = InterlockedExchange64(&s_p1_gpd.hw, 0);
        for (int k = 0; s_acw.on && k < s_acw.n_sub; k++) {   /* ACUT S3: the largest sub-ring high-water */
            const long long h2 = InterlockedExchange64(&s_p1_gsub[k].hw, 0);
            if (h2 > hw) hw = h2;
        }
        u32 qn;
        AcquireSRWLockExclusive(&s_p1_gpd.lk); qn = s_p1_gpd.qn; ReleaseSRWLockExclusive(&s_p1_gpd.lk);
        fprintf(stderr, "[p1gpd] per 5s: %s, ring %d MB; images direct %lld (%.1f MB, %.2f MB/frame, %.0f/frame); fallback to "
                        "the record: no ring %lld, too big %lld, ring full %lld, empty %lld; A ring-full waits %.1f ms (%lld), "
                        "retire polls %lld; ring high-water %.1f MB; signals %lld (coalesced %lld), pending %u; recorder: "
                        "pulled fallbacks read from the ring %lld; verify: ring vs record compared %lld MISMATCHES %lld%c",
                s_p1_gpd.map ? "on" : "NO RING", s_p1_gpd.mb, gv[P1G_DIRECT], (double)gv[P1G_BYTES] * mb,
                (double)gv[P1G_BYTES] * mb * pf, (double)gv[P1G_DIRECT] * pf, gv[P1G_FB_OFF], gv[P1G_FB_BIG], gv[P1G_FB_FULL],
                gv[P1G_FB_EMPTY], p1_ms(gv[P1G_W_T]), gv[P1G_W_N], gv[P1G_POLLS], (double)hw * mb, gv[P1G_SIGNALS],
                gv[P1G_COALESCE], qn, gv[P1G_R_RINGREAD], gv[P1G_V_N], gv[P1G_V_BAD], 10);
    }
    if (s_p1_gpc.n || s_p1_gpc.nt) {   /* gpcopy / P1_GPNT */
        static long long cl[P1C_N], wl[P1_GPC_MAX][4];
        long long cv[P1C_N];
        for (int i = 0; i < P1C_N; i++) { const long long x = s_p1_cn[i]; cv[i] = x - cl[i]; cl[i] = x; }
        char wb[P1_GPC_MAX * 64 + 8], sb[P1GC_NWHY * 40 + 8];
        int at = 0;
        wb[0] = 0;
        for (int w = 0; w < s_p1_gpc.n && at < (int)sizeof wb - 64; w++) {
            const long long x[4] = { s_p1_gpw[w].busy_t, s_p1_gpw[w].jobs, s_p1_gpw[w].bytes, s_p1_gpw[w].sleeps };
            long long y[4];
            for (int i = 0; i < 4; i++) { y[i] = x[i] - wl[w][i]; wl[w][i] = x[i]; }
            at += snprintf(wb + at, sizeof wb - (size_t)at, "%s w%d %.0f ms/%lld jobs/%.1f MB/%lld sleeps", w ? "," : "", w,
                           p1_ms(y[0]), y[1], (double)y[2] * mb, y[3]);
        }
        static const char* const wn[P1GC_NWHY] = { "sem", "ref", "label", "report", "2d", "flip", "user", "pass", "p1", "join" };
        long long st = 0, sn = 0;
        at = 0; sb[0] = 0;
        for (int i = 0; i < P1GC_NWHY; i++) {
            st += cv[P1C_SYNC_T + i]; sn += cv[P1C_SYNC_N + i];
            at += snprintf(sb + at, sizeof sb - (size_t)at, "%s %s %.1f (%lld)", i ? "," : "", wn[i], p1_ms(cv[P1C_SYNC_T + i]),
                           cv[P1C_SYNC_N + i]);
        }
        const long long mo = InterlockedExchange64(&s_p1_gpc.max_out, 0);
        fprintf(stderr, "[p1gpc] per 5s: %s, %d workers; images posted %lld (%.0f/frame), jobs %lld, %.1f MB (%.2f MB/frame), "
                        "A wrote small groups %.2f MB; workers:%s; A sync waits ms (n) %.1f (%lld) by reason:%s; fences "
                        "already done %lld; A ran %lld jobs itself; max outstanding at a fence %lld; job-ring-full waits %.1f ms "
                        "(%lld); recorder waits %.1f ms (%lld), ran %lld jobs; wakes %lld; P1_GPNT images by A %lld (%.1f MB)%c",
                g_p1_gpc_on ? "on" : s_p1_gpc.n ? "OFF (not started / failed)" : "copies by A", s_p1_gpc.n, cv[P1C_IMG],
                (double)cv[P1C_IMG] * pf, cv[P1C_JOBS], (double)cv[P1C_BYTES] * mb, (double)cv[P1C_BYTES] * mb * pf,
                (double)cv[P1C_A_SMALL] * mb, s_p1_gpc.n ? wb : " none", p1_ms(st), sn, sb, cv[P1C_FREE], cv[P1C_A_HELP], mo,
                p1_ms(cv[P1C_QFULL_T]), cv[P1C_QFULL_N], p1_ms(cv[P1C_R_WAIT_T]), cv[P1C_R_WAIT_N], cv[P1C_R_HELP],
                cv[P1C_WAKES], cv[P1C_NT_IMG], (double)cv[P1C_NT_BYTES] * mb, 10);
    }
    if (s_p1_cfg.ck || s_p1_cfg.tls || s_p1_cfg.dir) {   /* p1k2 (step 3) */
        char rb[2][200];
        for (int r = 0; r < 2; r++) {
            rb[r][0] = 0;
            if (r >= s_p1_cfg.k || !s_p1_cfg.ck) continue;
            const long long idle = s_p1_cfg.qpc_f ? rv[r][P1R_IDLE_Q] * 1000 / s_p1_cfg.qpc_f : 0;
            const long long bw = s_p1_cfg.qpc_f ? rv[r][P1R_BATON_Q] * 1000 / s_p1_cfg.qpc_f : 0;
            const long long busy = g_ld_p1_on && wall_ms > idle + bw ? wall_ms - idle - bw : 0;
            snprintf(rb[r], sizeof rb[r], "; recorder %d: busy %lld ms idle %lld ms baton-wait %lld ms, chunks %lld, sleeps %lld wakes %lld",
                     r, busy, idle, bw, rv[r][P1R_CHUNKS], rv[r][P1R_SLEEPS], rv[r][P1R_WAKES]);
        }
        const long long nck = rv[0][P1R_CHUNKS] + rv[1][P1R_CHUNKS];
        fprintf(stderr, "[p1k] per 5s: K=%d%s%s; per frame: chunks %.1f (cut: draws %.1f log-KB %.1f flip %.1f), ECL %.1f, "
                        "snapshots %.1f (A %.3f ms); ECL lag from the cut %.3f ms; cuts deferred inside BEGIN/END %lld, empty %lld, "
                        "at stop %lld; submits skipped: flip %lld stop %lld not-ready %lld no-pair %lld floor-defer %lld movie %lld "
                        "allocators %lld host-wait %lld; snapshot checks %lld MISMATCHES %lld; chunks under the baton %lld (K=2 "
                        "fallback: all of them), pipeline-queue producer moves %lld; TL hand-offs %lld; dir keys sent %lld used %lld "
                        "checks %lld MISMATCHES %lld; A waits: chunk table %.1f ms (%lld), stop %.1f ms (%lld)%c",
                s_p1_cfg.k, rb[0], rb[1], (double)v[P1S_CK_OPEN] * pf, (double)v[P1S_CK_CUT + P1_PUB_DRAWS] * pf,
                (double)v[P1S_CK_CUT + P1_PUB_KB] * pf, (double)v[P1S_CK_CUT + P1_PUB_FLIP] * pf, (double)v[P1S_ECL] * pf,
                (double)v[P1S_SNAPS] * pf, p1_ms(v[P1S_T_SNAP]) * pf, v[P1S_ECL] ? p1_ms(v[P1S_ECL_LAG_T]) / (double)v[P1S_ECL] : 0.0,
                v[P1S_CK_DEFER], v[P1S_CK_EMPTY], v[P1S_CK_CUT + P1_PUB_STOP], v[P1S_SUB_SKIP + P1_SUB_FLIP],
                v[P1S_SUB_SKIP + P1_SUB_STOP], v[P1S_SUB_SKIP + P1_SUB_NOTREADY], v[P1S_SUB_SKIP + P1_SUB_NOASYNC],
                v[P1S_SUB_SKIP + P1_SUB_FD], v[P1S_SUB_SKIP + P1_SUB_MOVIE], v[P1S_SUB_SKIP + P1_SUB_ALLOC],
                v[P1S_SUB_SKIP + P1_SUB_HOST], v[P1S_V_SNAPN], v[P1S_V_SNAP], s_p1_cfg.k > 1 ? nck : 0LL, v[P1S_PROD_HAND],
                v[P1S_TL_HAND], v[P1S_DIR_SENT], v[P1S_DIR_USED], v[P1S_V_DIRN], v[P1S_V_DIR], p1_ms(v[P1S_W_CK_T]),
                v[P1S_W_CK_N], p1_ms(v[P1S_W_STOP_T]), v[P1S_W_STOP_N], 10);
    }
    if (s_p1_acut.ibd || s_p1_acut.tm) {   /* ACUT S1 C1 / C2 */
        static long long il[P1I_N];
        long long iv[P1I_N];
        for (int i = 0; i < P1I_N; i++) {
            long long x = s_p1_in[i];
            for (int k = 0; k < aw; k++) x += s_acw_w[k].in[i];   /* ACUT S3 */
            iv[i] = x - il[i]; il[i] = x;
        }
        fprintf(stderr, "[acut-p1] per 5s: P1_IBDIRECT %s: draws %lld (%.0f/frame, %.2f MB/frame of indices into the GPU ring), "
                        "ring room taken %lld, not used by the record %lld, no room %lld; recorder: bound %lld, drawn another "
                        "way %lld; verify: ring vs record compared %lld MISMATCHES %lld; ACUT_TEXMEMO %s: hits %lld (%.0f/frame), "
                        "misses %lld; verify: compared %lld MISMATCHES %lld%c",
                !s_p1_acut.ibd ? "off" : g_p1_ibd_on ? "on" : "NO RING", iv[P1I_DRAWS], (double)iv[P1I_DRAWS] * pf,
                (double)iv[P1I_BYTES] * mb * pf, iv[P1I_TAKES], iv[P1I_UNUSED], iv[P1I_FB_ALLOC], iv[P1I_R_BOUND],
                iv[P1I_R_UNBOUND], iv[P1I_V_N], iv[P1I_V_BAD], s_p1_acut.tm ? "on" : "off", iv[P1I_TM_HIT],
                (double)iv[P1I_TM_HIT] * pf, iv[P1I_TM_MISS], iv[P1I_TM_V_N], iv[P1I_TM_V_BAD], 10);
    }
    if (s_p1_cfg.verify)
        fprintf(stderr, "[p1v] per 5s: %lld draws fetched again, %lld END register checks; mismatches: registers %lld counts %lld "
                        "layout %lld verts %lld gp raw %lld (of %lld) occurrence %lld cuts %lld program %lld texture bytes %lld; "
                        "binds whose texture differs in guest memory now %lld; raw draws checked %lld (inline %lld): "
                        "plan/bytes %lld refs %lld float4 %lld%c",
                v[P1S_V_DRAWS], v[P1S_V_REGN], v[P1S_V_REGS], v[P1S_V_COUNTS], v[P1S_V_LAYOUT], v[P1S_V_VERTS], v[P1S_V_GPRAW],
                v[P1S_V_GPN], v[P1S_V_OCC], v[P1S_V_CUTS], v[P1S_V_FP], v[P1S_V_TEXB], v[P1S_V_TEXLIVE],
                v[P1S_V_RAWN], v[P1S_V_INLN], v[P1S_V_RAW], v[P1S_V_RAWREFS], v[P1S_V_RAWCONV], 10);
    if (s_acw.on) p1_acut_stats(pf, wall_ms);   /* ACUT S3: [acut] (rsx_acut.inc) */
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < P1_MISS_N; i++) {
            struct { void* ra; long long n; int said; }* t = k ? (void*)s_p1_out : (void*)s_p1_miss;
            if (t[i].ra && t[i].said < 3 && t[i].n) {
                extern IMAGE_DOS_HEADER __ImageBase;
                t[i].said++;
                fprintf(stderr, "[p1] guest read %s at exe+0x%llX: %lld so far%c", k ? "outside a draw" : "outside the capture",
                        (unsigned long long)((const u8*)t[i].ra - (const u8*)&__ImageBase), t[i].n, 10);
            }
        }
}
