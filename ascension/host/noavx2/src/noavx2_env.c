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

static const char* const s_force[][2] = {
    { "NEXEC_INLINE", "0" },    /* COMB: EDGE geometry by the native driver (host/comb/spu/nd/drv/game: AVX2) */
    { "NCONV", "0" },
    { "W2_IDX", "0" },          /* kit w2_idx16_pass (AVX2; its own check is off under PS3_NO_AVX2 too) */
    { "EDGE_HLE", "0" },        /* n218_hle.c calls the AVX2 natives directly */
    { "SPU_NATIVE", "218:D158,226:4030" },   /* only the natives with no AVX2/FMA */
    { "LD_VTX_FAST", "0" },     /* kit rsx_vertex_compact.c (AVX2+FMA; its check is off under PS3_NO_AVX2 too) */
    { "SPU_NXF", "0" },         /* wip/kern/nx_fast_kern.c: 330/329 entries by spu_register_function (not SPU_NATIVE) */
    { "SPU_FRAG_NATIVE", "0" }, /* wip/frag/n310_frag.c: 310/330 entries by spu_register_function */
    { "EDGE_KERN_LIGHT", "0" }, /* wip/kern/k218_light2.c (registered natives; SPU_NATIVE filters them too) */
    { "EDGE_KERN_MISC", "0" },  /* wip/kern/k218_misc.c (same) */
    { "SPU_N301_FAST", "0" },   /* wip/frag301/n301_fast.c (same) */
    { "GEN6_NATIVE", "0" },     /* natives/gen6 (own CPU check too; off here so the log says so on any CPU) */
    { "NJ200L", "0" },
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
    fprintf(stderr, "[noavx2] fallback build for CPUs without AVX2/FMA (SSE4.2): %s; UCRT FMA3 %s\n",
            keep ? "switches NOT forced (NA_KEEP_SWITCHES=1)" : "AVX2-only switches forced off",
            nofma3 ? "off (NA_NO_FMA3=1)" : "as the CPU has it");
}
#pragma section(".CRT$XCN", read)
__declspec(allocate(".CRT$XCN")) __attribute__((used)) static void (*const s_noavx2_env)(void) = noavx2_env_init;
