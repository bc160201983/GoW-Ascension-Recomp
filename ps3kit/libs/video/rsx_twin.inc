/* The second copy of a character (EDGE_TWIN, default on; =0 off). Included by cellGcmSys.c.
 *
 * In the throne room scene of chapter 16 the title sends two whole sets of Kratos' meshes to the same place: the one to
 * be seen and one in the glowing restore material. Every lit piece has a ZPASS report of its own (its depth pass is
 * what the report counts), and the EDGE job builds no geometry when its report counted 0. The glowing set lies behind
 * the other one's depth, so all of its reports count 0 and the console never shows it.
 *
 * Our count comes from the GPU two to four frames after the job has asked, so the job is told "visible", and he glows.
 * This file answers those jobs from the piece's own last counts instead, and only for such pairs:
 *   - a piece = the address of its vertex stream; its shape = a hash of the stream. Two pieces with one shape, both in
 *     use and with the same bones in the same frame, are twins (two characters of one kind have different bones). A piece without a twin is never touched (and nothing is measured for it).
 *   - a rigid piece (no bones: the eyes, the teeth) counts as a twin only of the piece that lies as far away in memory as
 *     the skinned twins of the same two sets do. Props share shapes too, and those must stay out of this.
 *   - tw_job (EDGE job): ties the piece to its report. The job mostly runs before the walker reaches the GET_REPORT;
 *     the slot then still holds the title's marks (word +12 not 0) and the piece waits for that slot's next report.
 *   - tw_walk (walker, at the GET_REPORT word) numbers the report; the live engine carries the number with the report's
 *     queries (rsx_live_draw_twin_tag) and gives the count back under it (gcm_twin_count).
 *   - a piece is left out while its newest counts are 0 and its twin is seen; after TW_SURE frames of that it is known
 *     as the hidden twin and stays out over cuts, until it was seen in two frames running or is sent without its twin.
 * A piece never counted, or whose counts stopped coming, is drawn. So one of two twins is always drawn, except where
 * both really counted 0.
 *
 * EDGE_TWIN_LOG=1: each piece's state once a second. */
#define TW_NMESH  1024u      /* pieces (open addressing by stream address) */
#define TW_NSHAPE 1024u      /* shapes: 8 pieces each */
#define TW_NSLOT  8192u      /* report slots (open addressing by address) */
#define TW_NREP   16384u     /* numbered reports in flight */
#define TW_RECENT 12u        /* flips a count stays good for (a count is 2-4 flips old when it comes) */
#define TW_START  16u        /* flips a piece may be judged without a fresh count, after it (re)appeared */
#define TW_SURE   30u        /* frames counted 0 with the twin seen: known as the hidden one */
#define TW_IDLE   60u        /* flips without a pair of twins: measuring ends */
typedef struct {
    u32 key, shape;
    u32 job_fl, since_fl;    /* flip of its last job; of the first job after a pause */
    u32 res_fl;              /* flip of the newest report that was counted (0: none yet) */
    u32 zeros, zeros0;       /* frames running that counted 0; the same before the newest frame */
    u32 ones, ones0;         /* frames running that counted something */
    u8  any, seen, out;      /* the newest frame's reports: one of them counted; it is visible; it is the hidden twin */
    u8  rigid;               /* no bones */
    u8  alone;               /* its last job came without its twin's */
    u32 mate;                /* key of the piece that had the same shape and bones in one frame */
    u8  later;               /* its report comes after its twin's in the frame (drawn behind it) */
    u32 rep_ea, rep_fl;      /* its last job's report */
    u32 pose;                /* a hash of that job's bones (the log only) */
} tw_mesh;
typedef struct { u32 ea, walked, written, fl, wait_key, wait_fl; } tw_slot;
typedef struct { u32 seq, key, fl; int res; } tw_rep;   /* res: 0 not in, 1 counted 0, 2 counted something, 3 not known */
static struct {
    SRWLOCK lock;
    tw_mesh mesh[TW_NMESH];
    u32 shape[TW_NSHAPE][8];                             /* mesh index + 1 */
    tw_slot slot[TW_NSLOT];
    tw_rep rep[TW_NREP];
    u32 seq;
    struct { u32 by, fl; } dist[4];                      /* how far apart skinned twins lie; flip of the last such pair */
    volatile u32 pair_fl;                                /* flip + 1 of the last job that had a twin */
    unsigned long long n_job, n_out, n_guess, n_zero, n_some, n_unk, n_early, t_log;
    long n_right, n_wrong, n_same, n_diff;                               /* tw_mesh.later against the first counts */
} s_tw = { SRWLOCK_INIT };
static int s_tw_on = -1, s_tw_log;

static int tw_on(void)
{
    if (__builtin_expect(s_tw_on < 0, 0)) {
        const char* e = getenv("EDGE_TWIN");
        const char* l = getenv("EDGE_TWIN_LOG");
        s_tw_log = l && l[0] == '1';
        s_tw_on = !(e && e[0] == '0');
    }
    return s_tw_on;
}
static inline u32 tw_now(void) { return s_flip_request_count + 1u; }   /* (never 0 in practice: 0 = never) */
/* Twins are in use: number the reports and count them. */
int gcm_twin_want(void) { const u32 p = s_tw.pair_fl; return p && tw_now() - p <= TW_IDLE; }

static inline u32 tw_bucket(u32 shape) { return (shape >> 1) & (TW_NSHAPE - 1u); }   /* bit 0 is always set */

static tw_mesh* tw_find(u32 key, int make)
{
    u32 i = (key >> 4) * 2654435761u >> 22, old = i;
    for (u32 k = 0; k < 8u; k++, i = (i + 1u) & (TW_NMESH - 1u)) {
        tw_mesh* m = &s_tw.mesh[i];
        if (m->key == key) return m;
        if (!m->key) { if (!make) return NULL; m->key = key; return m; }
        if ((int)(s_tw.mesh[old].job_fl - m->job_fl) > 0) old = i;
    }
    if (!make) return NULL;
    memset(&s_tw.mesh[old], 0, sizeof(tw_mesh));
    s_tw.mesh[old].key = key;
    return &s_tw.mesh[old];
}
static tw_slot* tw_slot_of(u32 ea)
{
    u32 i = (ea >> 4) * 2654435761u >> 19, old = i;
    for (u32 k = 0; k < 8u; k++, i = (i + 1u) & (TW_NSLOT - 1u)) {
        tw_slot* s = &s_tw.slot[i];
        if (s->ea == ea) return s;
        if (!s->ea) { s->ea = ea; return s; }
        if ((int)(s_tw.slot[old].fl - s->fl) > 0) old = i;
    }
    memset(&s_tw.slot[old], 0, sizeof(tw_slot));
    s_tw.slot[old].ea = ea;
    return &s_tw.slot[old];
}
static void tw_dist_add(u32 a, u32 b, u32 now)
{
    const u32 by = a > b ? a - b : b - a;
    int to = 0;
    for (int k = 0; k < 4; k++) {
        if (s_tw.dist[k].by == by) { to = k; break; }
        if ((int)(s_tw.dist[to].fl - s_tw.dist[k].fl) > 0) to = k;
    }
    s_tw.dist[to].by = by; s_tw.dist[to].fl = now;
}
static int tw_dist_is(u32 a, u32 b, u32 now)
{
    const u32 by = a > b ? a - b : b - a;
    for (int k = 0; k < 4; k++) if (s_tw.dist[k].by == by && s_tw.dist[k].fl && now - s_tw.dist[k].fl <= TW_IDLE) return 1;
    return 0;
}
/* The piece's twin: the other piece of its shape that is in use now (the visible one if there are more). */
static tw_mesh* tw_other(const tw_mesh* m, u32 now)
{
    const u32* b = s_tw.shape[tw_bucket(m->shape)];
    tw_mesh* best = NULL;
    for (int k = 0; k < 8; k++) {
        tw_mesh* o = b[k] ? &s_tw.mesh[b[k] - 1u] : NULL;
        if (!o || o == m || o->shape != m->shape || !o->key || now - o->job_fl > 2u) continue;
        if (o->rigid != m->rigid || (m->rigid ? !tw_dist_is(m->key, o->key, now) : m->mate != o->key)) continue;
        if (!best || (o->seen && !best->seen)) best = o;
    }
    return best;
}
static void tw_shape_add(tw_mesh* m, u32 now)
{
    u32* b = s_tw.shape[tw_bucket(m->shape)];
    const u32 id = (u32)(m - s_tw.mesh) + 1u;
    int to = 0; u32 age = 0;
    for (int k = 0; k < 8; k++) {
        if (b[k] == id) return;
        const tw_mesh* x = b[k] ? &s_tw.mesh[b[k] - 1u] : NULL;   /* (its entry may hold another shape by now) */
        const u32 a = x && tw_bucket(x->shape) == tw_bucket(m->shape) ? now - x->job_fl : ~0u;
        if (a > age) { age = a; to = k; }
    }
    b[to] = id;
}

/* One report of a piece has been counted (in any order within a frame; frames come in order). */
static void tw_apply(u32 key, u32 fl, int res)
{
    tw_mesh* m = tw_find(key, 0);
    if (!m) return;
    if (res == 3) { s_tw.n_unk++; return; }
    if (res == 2) s_tw.n_some++; else s_tw.n_zero++;
    if (m->res_fl && (int)(fl - m->res_fl) < 0) return;
    if (fl != m->res_fl) {
        const int gap = !m->res_fl || fl - m->res_fl > TW_RECENT;
        m->zeros0 = gap ? 0u : m->zeros;
        m->ones0 = gap ? 0u : m->ones;
        m->any = 0; m->res_fl = fl;
    }
    if (res == 2) m->any = 1;
    if (m->any) {
        m->ones = m->ones0 + 1u; m->zeros = 0;
        m->seen = m->ones >= 2u || (!m->out && m->zeros0 < 2u);   /* a single count after zeros is noise at its edges */
        if (m->ones >= 2u) m->out = 0;
    } else {
        m->zeros = m->zeros0 + 1u; m->ones = 0; m->seen = 0;
        if (m->zeros >= TW_SURE && !m->out) {
            const tw_mesh* o = tw_other(m, tw_now());
            if (o && o->seen) m->out = 1;
        }
    }
}
static void tw_bind(u32 seq, u32 key)
{
    tw_rep* r = &s_tw.rep[seq & (TW_NREP - 1u)];
    if (!seq || r->seq != seq || r->key == key) return;
    r->key = key;
    if (r->res) tw_apply(key, r->fl, r->res);   /* its count was faster than the job */
}
/* 1: the piece is to be left out. */
static int tw_judge(tw_mesh* m, const tw_mesh* o, u32 now)
{
    const int fresh = m->res_fl && now - m->res_fl <= TW_RECENT;
    const int o_seen = o && o->seen && now - o->res_fl <= TW_RECENT;
    if (fresh) return !m->seen && (m->out || o_seen);
    if (m->out && now - m->since_fl <= 1u) return 1;     /* back after a cut: its twin's job may come after it */
    if (!o || now - m->since_fl > TW_START) return 0;   /* alone, or no counts come: drawn */
    if (m->out) return 1;
    /* Both came up together and neither was counted yet: the one drawn second is behind the other. */
    if (!m->res_fl && !o->res_fl && m->later && !o->later) { s_tw.n_guess++; return 1; }
    return 0;
}

/* Which skinned piece is the same one of the other set: one shape, and the same bones in this frame. */
static void tw_mate(tw_mesh* m, u32 now)
{
    const u32* b = s_tw.shape[tw_bucket(m->shape)];
    for (int k = 0; k < 8; k++) {
        tw_mesh* o = b[k] ? &s_tw.mesh[b[k] - 1u] : NULL;
        if (!o || o == m || !o->key || o->shape != m->shape || o->rigid) continue;
        if (o->rep_fl != now || m->rep_ea - o->rep_ea + 0x4000u >= 0x8000u) continue;   /* one frame's bank */
        if (o->pose == m->pose) { m->mate = o->key; o->mate = m->key; s_tw.n_same++; }
        else {
            s_tw.n_diff++;
            if (m->mate == o->key || o->mate == m->key) { m->mate = o->mate = 0; m->out = o->out = 0; }
        }
    }
}

/* EDGE job (any SPU worker): a lit piece whose output has the restore material's attribute, and its report.
 * waiting: the job found the title's marks in the slot. pose: 0 = no bones. Returns 1: build nothing. */
int gcm_twin_job(u32 rep_ea, int waiting, u32 key, u32 shape, u32 pose)
{
    if (!key || !tw_on()) return 0;
    AcquireSRWLockExclusive(&s_tw.lock);
    const u32 now = tw_now();
    u32 prev = now;
    tw_mesh* m = tw_find(key, 1);
    if (m->shape != shape) {   /* new, or other data at the address */
        memset(m, 0, sizeof *m);
        m->key = key; m->shape = shape; m->since_fl = now;
    } else { prev = m->job_fl; if (now - prev > TW_RECENT) m->since_fl = now; }
    m->job_fl = now; m->rigid = pose == 0u;
    tw_shape_add(m, now);
    s_tw.n_job++;
    /* its report */
    tw_slot* s = tw_slot_of(rep_ea);
    if (waiting && vm_read32(rep_ea + 12u) == 0u) waiting = 0;   /* written since the job read it */
    if (waiting && s->walked == s->written) { s->wait_key = key; s->wait_fl = now; s->fl = now; s_tw.n_early++; }
    else tw_bind(waiting ? s->walked : s->written, key);
    m->rep_ea = rep_ea; m->rep_fl = now; m->pose = pose;
    if (!m->rigid) tw_mate(m, now);
    tw_mesh* o = tw_other(m, now);
    int out = 0;
    if (o) {
        s_tw.pair_fl = now;
        if (!m->rigid) tw_dist_add(m->key, o->key, now);
        if (o->rep_fl == now && rep_ea - o->rep_ea + 0x4000u < 0x8000u) {   /* both in one frame's bank: their order */
            m->later = rep_ea > o->rep_ea;
            o->later = !m->later;
        }
    }
    if (o && now - o->job_fl <= 1u) m->alone = 0;            /* its twin is being sent */
    else if (m->alone || now - prev <= 1u) { m->alone = 1; m->out = 0; o = NULL; }   /* sent without it: drawn */
    else m->alone = 1;                                        /* the first job after a pause: its twin's may come after it */
    if (o || m->out) out = tw_judge(m, o, now);
    if (out) s_tw.n_out++;
    ReleaseSRWLockExclusive(&s_tw.lock);
    return out;
}

/* Walker, at a ZPASS GET_REPORT word: the report's number (0: not wanted). */
static u32 tw_walk(u32 rep_ea)
{
    AcquireSRWLockExclusive(&s_tw.lock);
    const u32 now = tw_now();
    if (++s_tw.seq == 0u) s_tw.seq = 1u;
    const u32 seq = s_tw.seq;
    tw_rep* r = &s_tw.rep[seq & (TW_NREP - 1u)];
    r->seq = seq; r->key = 0; r->fl = now; r->res = 0;
    tw_slot* s = tw_slot_of(rep_ea);
    s->walked = seq; s->fl = now;
    if (s->wait_key) {
        if (now - s->wait_fl <= 1u) r->key = s->wait_key;   /* a job came first: this is its report */
        s->wait_key = 0;
    }
    ReleaseSRWLockExclusive(&s_tw.lock);
    return seq;
}
/* The report is in guest memory (after tw_walk; with ACUT_FRONT a little later). */
static void tw_written(u32 rep_ea)
{
    AcquireSRWLockExclusive(&s_tw.lock);
    tw_slot* s = tw_slot_of(rep_ea);
    s->written = s->walked;
    ReleaseSRWLockExclusive(&s_tw.lock);
}
/* Live engine: report `seq` is counted. n: 0 no sample passed, 1 some did, -1 not known (a draw was dropped). */
void gcm_twin_count(u32 seq, int n)
{
    AcquireSRWLockExclusive(&s_tw.lock);
    tw_rep* r = &s_tw.rep[seq & (TW_NREP - 1u)];
    if (r->seq == seq && !r->res) {
        r->res = n < 0 ? 3 : n ? 2 : 1;
        if (r->key) {
            tw_mesh* m = tw_find(r->key, 0);
            const int first = m && !m->res_fl;
            tw_apply(r->key, r->fl, r->res);
            if (first && m->res_fl) {
                const tw_mesh* o = tw_other(m, tw_now());
                if (o && m->later != o->later) { if ((m->later != 0) == (m->any == 0)) s_tw.n_right++; else s_tw.n_wrong++; }
            }
        }
    }
    ReleaseSRWLockExclusive(&s_tw.lock);
}
/* The live engine's present, while twins are in use: the log. */
void gcm_twin_frame(void)
{
    const unsigned long long t = ps3_qpc_us();
    if (t - s_tw.t_log < (s_tw_log ? 1000000ull : 5000000ull)) return;
    AcquireSRWLockExclusive(&s_tw.lock);
    const u32 now = tw_now();
    u32 n = 0, no = 0, nz = 0;
    for (u32 i = 0; i < TW_NMESH; i++) {
        const tw_mesh* m = &s_tw.mesh[i];
        if (!m->key || now - m->job_fl > 2u) continue;
        const tw_mesh* o = tw_other(m, now);
        if (!o) continue;
        n++; no += m->out; nz += m->res_fl && !m->seen;
        if (s_tw_log)
            fprintf(stderr, "[twin] f%u %08X shape %08X rep %08X %s%s%s zeros %u ones %u age %d | twin %08X %s%c", now, m->key, m->shape,
                    m->rep_ea, m->seen ? "SEEN" : m->res_fl ? "zero" : "new", m->out ? " OUT" : "", m->later ? " later" : "",
                    m->zeros, m->ones, m->res_fl ? (int)(now - m->res_fl) : -1, o->key, o->seen ? "SEEN" : "zero", 10);
    }
    static int lines;
    if (n && (s_tw_log || lines < 24)) {
        lines++;
        fprintf(stderr, "[twin] second copies: %u pieces in pairs (%u counted 0, %u known hidden) | jobs %llu, before their report %llu, left out "
                        "%llu (%llu before the first count) | counts: 0 %llu, some %llu, not known %llu | order right %ld wrong %ld, pose same %ld not %ld%c",
                n, nz, no, s_tw.n_job, s_tw.n_early, s_tw.n_out, s_tw.n_guess, s_tw.n_zero, s_tw.n_some, s_tw.n_unk,
                s_tw.n_right, s_tw.n_wrong, s_tw.n_same, s_tw.n_diff, 10);
    }
    s_tw.n_job = s_tw.n_early = s_tw.n_out = s_tw.n_guess = s_tw.n_zero = s_tw.n_some = s_tw.n_unk = 0;
    s_tw.t_log = t;
    ReleaseSRWLockExclusive(&s_tw.lock);
}
