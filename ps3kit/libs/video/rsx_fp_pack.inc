/*
 * FPDYN v2 shader pack reader (rsx_fp_pack.inc): optional pre-compressed DXIL pack
 * (fpdyn_pack_v2.bin beside the exe or LD_FP_PACK=<file>).
 * Magic "FDP2", XPRESS_HUFF / LZMS chunks via cabinet.dll, verified by tables hash
 * and per-entry DXIL FNV-1a hash. Any error cleanly falls back to disk cache / DXC.
 */
typedef struct { u64 hash, dxil_hash; u32 text_len, chunk, off, len; } ld_fpk_ent;
typedef struct { u64 off; u32 clen, ulen; } ld_fpk_chk;
static struct {
    volatile LONG state;   /* 0 unopened, 1 open, -1 absent/off/bad */
    HANDLE fh; u32 algo, n_ent, n_chk; u64 max_u;
    ld_fpk_ent* ent; ld_fpk_chk* chk;
    HMODULE cab;
    BOOL (WINAPI *open_d)(DWORD, void*, HANDLE*);
    BOOL (WINAPI *decomp)(HANDLE, const void*, SIZE_T, void*, SIZE_T, SIZE_T*);
    BOOL (WINAPI *close_d)(HANDLE);
    volatile LONG64 hits, misses, rejects, unpacks, unpack_us;
} s_fpk;
static SRWLOCK s_fpk_lock = SRWLOCK_INIT;
static __declspec(thread) HANDLE t_fpk_dec;
static __declspec(thread) u8* t_fpk_buf;
static __declspec(thread) u32 t_fpk_cap;
static __declspec(thread) u32 t_fpk_last_chk = ~0u;
static __declspec(thread) u32 t_fpk_last_ulen;

static int ld_fpk_pread(u64 off, void* dst, u32 n)
{
    OVERLAPPED ov; memset(&ov, 0, sizeof ov);
    ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    return ReadFile(s_fpk.fh, dst, n, &got, &ov) && got == n;
}
static int ld_fpk_open(void)
{
    LONG st = InterlockedCompareExchange(&s_fpk.state, 0, 0);
    if (st) return st == 1;
    AcquireSRWLockExclusive(&s_fpk_lock);
    st = s_fpk.state;
    if (st) { ReleaseSRWLockExclusive(&s_fpk_lock); return st == 1; }
    char path[MAX_PATH] = {0};
    const char* e = getenv("LD_FP_PACK");
    if (e && e[0] == '0' && !e[1]) { s_fpk.state = -1; ReleaseSRWLockExclusive(&s_fpk_lock); return 0; }
    if (e && *e) snprintf(path, sizeof path, "%s", e);
    else {
        GetModuleFileNameA(NULL, path, MAX_PATH);
        char* s = strrchr(path, '\\'); if (s) *s = 0;
        snprintf(path + strlen(path), sizeof path - strlen(path), "\\shaders\\fpdyn_pack_v2.bin");
    }
    HANDLE fh = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) { s_fpk.state = -1; ReleaseSRWLockExclusive(&s_fpk_lock); return 0; }
    LARGE_INTEGER fsz; u8 hdr[48]; DWORD got = 0;
    if (!GetFileSizeEx(fh, &fsz) || !ReadFile(fh, hdr, 48, &got, NULL) || got != 48 || memcmp(hdr, "FDP2", 4) != 0) {
        CloseHandle(fh); s_fpk.state = -1; ReleaseSRWLockExclusive(&s_fpk_lock); return 0;
    }
    u32 ver, algo, n_ent, n_chk; u64 ent_off, chk_off, tab_hash;
    memcpy(&ver, hdr + 4, 4); memcpy(&algo, hdr + 8, 4);
    memcpy(&n_ent, hdr + 12, 4); memcpy(&n_chk, hdr + 16, 4);
    memcpy(&ent_off, hdr + 20, 8); memcpy(&chk_off, hdr + 28, 8); memcpy(&tab_hash, hdr + 36, 8);
    const u64 esz = (u64)n_ent * sizeof(ld_fpk_ent), csz = (u64)n_chk * sizeof(ld_fpk_chk);
    if (ver != 2u || !n_ent || !n_chk || n_ent > 1000000u || n_chk > 1000000u ||
        ent_off + esz > (u64)fsz.QuadPart || chk_off + csz > (u64)fsz.QuadPart) {
        CloseHandle(fh); s_fpk.state = -1; ReleaseSRWLockExclusive(&s_fpk_lock); return 0;
    }
    s_fpk.fh = fh;
    ld_fpk_ent* ent = (ld_fpk_ent*)malloc((size_t)esz);
    ld_fpk_chk* chk = (ld_fpk_chk*)malloc((size_t)csz);
    int ok = ent && chk && ld_fpk_pread(ent_off, ent, (u32)esz) && ld_fpk_pread(chk_off, chk, (u32)csz);
    if (ok) {
        u64 h = fnv1a(ent, (u32)esz, 1469598103934665603ull);
        h = fnv1a(chk, (u32)csz, h);
        if (h != tab_hash) ok = 0;
    }
    u64 max_u = 0;
    for (u32 i = 0; ok && i < n_chk; i++) {
        if (chk[i].off + chk[i].clen > (u64)fsz.QuadPart || chk[i].ulen > (16u << 20)) ok = 0;
        if (chk[i].ulen > max_u) max_u = chk[i].ulen;
    }
    for (u32 i = 0; ok && i < n_ent; i++) {
        if (i && ent[i].hash < ent[i - 1].hash) ok = 0;
        if (ent[i].chunk >= n_chk || (u64)ent[i].off + ent[i].len > chk[ent[i].chunk].ulen) ok = 0;
    }
    HMODULE cab = ok ? LoadLibraryA("cabinet.dll") : NULL;
    if (cab) {
        s_fpk.open_d = (BOOL (WINAPI*)(DWORD, void*, HANDLE*))(void*)GetProcAddress(cab, "CreateDecompressor");
        s_fpk.decomp = (BOOL (WINAPI*)(HANDLE, const void*, SIZE_T, void*, SIZE_T, SIZE_T*))(void*)GetProcAddress(cab, "Decompress");
        s_fpk.close_d = (BOOL (WINAPI*)(HANDLE))(void*)GetProcAddress(cab, "CloseDecompressor");
    }
    if (!ok || !s_fpk.open_d || !s_fpk.decomp || !s_fpk.close_d) {
        free(ent); free(chk); if (cab) FreeLibrary(cab); CloseHandle(fh); s_fpk.fh = NULL;
        s_fpk.state = -1; ReleaseSRWLockExclusive(&s_fpk_lock); return 0;
    }
    s_fpk.algo = algo; s_fpk.n_ent = n_ent; s_fpk.n_chk = n_chk; s_fpk.max_u = max_u;
    s_fpk.ent = ent; s_fpk.chk = chk; s_fpk.cab = cab;
    InterlockedExchange(&s_fpk.state, 1);
    ReleaseSRWLockExclusive(&s_fpk_lock);
    fprintf(stderr, "[fpdyn-pack] opened %s (%u entries, %u chunks, %.1f MB)\n", path, n_ent, n_chk, (double)fsz.QuadPart / 1048576.0);
    return 1;
}
static int ld_fpk_on(void) { return !s_ld_vk && ld_fpk_open(); }   /* the pack holds DXIL */
static const ld_fpk_ent* ld_fpk_find(u64 hash, u32 text_len)
{
    if (s_fpk.state != 1) return NULL;
    u32 lo = 0, hi = s_fpk.n_ent;
    while (lo < hi) { const u32 m = (lo + hi) >> 1; if (s_fpk.ent[m].hash < hash) lo = m + 1; else hi = m; }
    for (u32 i = lo; i < s_fpk.n_ent && s_fpk.ent[i].hash == hash; i++)
        if (s_fpk.ent[i].text_len == text_len) return &s_fpk.ent[i];
    return NULL;
}
static int ld_fpk_has(u64 hash, u32 text_len) { return ld_fpk_find(hash, text_len) != NULL; }
static ID3DBlob* ld_fpk_get(u64 hash, u32 text_len)
{
    const ld_fpk_ent* x = ld_fpk_find(hash, text_len);
    if (!x) { InterlockedIncrement64(&s_fpk.misses); return NULL; }
    const ld_fpk_chk* c = &s_fpk.chk[x->chunk];
    if (t_fpk_last_chk != x->chunk) {
        if (!t_fpk_dec && !s_fpk.open_d(s_fpk.algo, NULL, &t_fpk_dec)) { InterlockedIncrement64(&s_fpk.rejects); return NULL; }
        if (t_fpk_cap < c->ulen) {
            u8* nb = (u8*)realloc(t_fpk_buf, c->ulen);
            if (!nb) { InterlockedIncrement64(&s_fpk.rejects); return NULL; }
            t_fpk_buf = nb; t_fpk_cap = c->ulen;
        }
        u8* cb = (u8*)malloc(c->clen);
        if (!cb) { InterlockedIncrement64(&s_fpk.rejects); return NULL; }
        const u64 t0 = ps3_qpc_us();
        SIZE_T out_n = 0;
        const int ok = ld_fpk_pread(c->off, cb, c->clen) &&
                       s_fpk.decomp(t_fpk_dec, cb, c->clen, t_fpk_buf, c->ulen, &out_n) && out_n == c->ulen;
        free(cb);
        InterlockedIncrement64(&s_fpk.unpacks);
        InterlockedExchangeAdd64(&s_fpk.unpack_us, (LONG64)(ps3_qpc_us() - t0));
        if (!ok) { t_fpk_last_chk = ~0u; InterlockedIncrement64(&s_fpk.rejects); return NULL; }
        t_fpk_last_chk = x->chunk; t_fpk_last_ulen = c->ulen;
    }
    if ((u64)x->off + x->len > t_fpk_last_ulen ||
        fnv1a(t_fpk_buf + x->off, x->len, 1469598103934665603ull) != x->dxil_hash) {
        InterlockedIncrement64(&s_fpk.rejects);
        return NULL;
    }
    ID3DBlob* b = NULL;
    if (FAILED(D3DCreateBlob(x->len, &b)) || !b) return NULL;
    memcpy(b->lpVtbl->GetBufferPointer(b), t_fpk_buf + x->off, x->len);
    InterlockedIncrement64(&s_fpk.hits);
    return b;
}
