/* noavx2 (host/noavx2, 2026-11-21): only in the fallback exe for CPUs without AVX2/FMA (AscensionRecomp.sse.exe).
 *
 * 1. Forces OFF (not a default: the value is overwritten) every switch whose code is AVX2/FMA with no CPU check of
 *    its own, so those jobs run on the lifted SPU code. The list is in s_force below; why each one is there is in
 *    host/noavx2/NOTES.md (from the instruction scan of the exe). NA_KEEP_SWITCHES=1: do not force (tests only).
 * 2. A first-chance handler for STATUS_ILLEGAL_INSTRUCTION (0xC000001D) that writes the faulting address as an exe
 *    offset ("[noavx2] illegal instruction at exe+0x...") to the log, so a tester's log names what was missed.
 * 3. NA_NO_FMA3=1 (tests on an AVX2 PC): _set_FMA3_enable(0), the UCRT's fma()/fmaf() take their software path as
 *    on a CPU without FMA3.
 * Runs from .CRT$XCN: before the natives' registrations in .CRT$XCS (nx_fast_kern.c, k218_light2.c) and .CRT$XCT
 * (n310_frag.c, n301_fast.c), comb_env.c (constructor 1000 = .CRT$XCT01000) and every default constructor. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#ifndef PS3_NO_AVX2
#error "noavx2_env.c belongs to the noavx2 build only"
#endif

/* Only AVX-512 / wip kernel files remain forced off: COMB EDGE driver (NEXEC_INLINE/NCONV/NCONV_DEC_EXT),
 * n218/EDGE_HLE, wave2, gen6/nj200l, n301_fast are compiled to pure SSE4.2 via na_avx2emu.h; W2_IDX has a
 * native SSE4.1 pass; LD_VTX_FAST/F240_CUT/N210_FAST/N201_DATOM/P1 have zero AVX2 under PS3_NO_AVX2. */
static const char* const s_force[][2] = {
    { "SPU_NXF", "0" },         /* wip/kern/nx_fast_kern.c (AVX-512/AVX2; COMB handles 305/316/329/330) */
    { "SPU_NXF_AB", "0" },      /* prevent A/B registration of nx_fast_kern.c */
    { "SPU_FRAG_NATIVE", "0" }, /* wip/frag/n310_frag.c (AVX-512/AVX2; COMB handles 310/330) */
    { "EDGE_KERN_LIGHT", "0" }, /* wip/kern/k218_light2.c (16-lane AVX-512) */
    { "EDGE_KERN_MISC", "0" },  /* wip/kern/k218_misc.c (AVX-512 duplicate of n218_agent4) */
    { "EDGE_KERN_AB", "0" },    /* prevent A/B registration of k218_light2/k218_misc/nx_fast_kern */
    { "SPU_N301_FAST", "0" },   /* wip/frag301/n301_fast.c (FMA-only fast pass; delegates to SSE4.2 x-form) */
    { NULL, NULL }
};

static void na_set(const char* name, const char* value)
{
    SetEnvironmentVariableA(name, value);
    _putenv_s(name, value);
}

static PVOID s_base;
static LONG CALLBACK na_veh(PEXCEPTION_POINTERS ep)
{
    if (ep && ep->ExceptionRecord && ep->ExceptionRecord->ExceptionCode == 0xC000001Du) {
        const ULONG_PTR a = (ULONG_PTR)ep->ExceptionRecord->ExceptionAddress;
        fprintf(stderr, "[noavx2] illegal instruction at exe+0x%llX (address %p): an AVX2/FMA path this CPU cannot "
                        "run was entered; please send this log\n",
                (unsigned long long)(a - (ULONG_PTR)s_base), (void*)a);
        fflush(stderr);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void noavx2_env_init(void)
{
    s_base = GetModuleHandleA(NULL);
    AddVectoredExceptionHandler(1, na_veh);
    char b[8];
    const DWORD k = GetEnvironmentVariableA("NA_KEEP_SWITCHES", b, sizeof b);
    const int keep = k > 0 && k < sizeof b && b[0] == '1';
    if (!keep)
        for (int i = 0; s_force[i][0]; i++) na_set(s_force[i][0], s_force[i][1]);
    const DWORD f = GetEnvironmentVariableA("NA_NO_FMA3", b, sizeof b);
    const int nofma3 = f > 0 && f < sizeof b && b[0] == '1';
    if (nofma3) _set_FMA3_enable(0);
    fprintf(stderr, "[noavx2] SSE4.2 build (COMB/EDGE/wave2/gen6 SSE4.2 natives active): %s; UCRT FMA3 %s\n",
            keep ? "switches NOT forced (NA_KEEP_SWITCHES=1)" : "AVX-512 wip kernels forced off",
            nofma3 ? "off (NA_NO_FMA3=1)" : "as the CPU has it");
}
#pragma section(".CRT$XCN", read)
__declspec(allocate(".CRT$XCN")) __attribute__((used)) static void (*const s_noavx2_env)(void) = noavx2_env_init;
