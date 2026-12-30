/*
 * ps3recomp - Windows live renderer on Vulkan: DXC SPIR-V compiler and validator.
 * See rsx_vk_shader.h.
 */
#include "rsx_vk_shader.h"

#include <objbase.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_LOG(...) fprintf(stderr, "[vulkan] " __VA_ARGS__)

/* ---------------------------------------------------------------------------
 * Minimal C COM definitions for dxcompiler.dll (IDxcCompiler3 / IDxcResult)
 * -------------------------------------------------------------------------*/
typedef struct { const void* Ptr; SIZE_T Size; UINT Encoding; } vk_dxc_buffer;
typedef struct vk_dxc_blob vk_dxc_blob;
typedef struct {
    HRESULT (STDMETHODCALLTYPE* QueryInterface)(vk_dxc_blob*, REFIID, void**);
    ULONG   (STDMETHODCALLTYPE* AddRef)(vk_dxc_blob*);
    ULONG   (STDMETHODCALLTYPE* Release)(vk_dxc_blob*);
    LPVOID  (STDMETHODCALLTYPE* GetBufferPointer)(vk_dxc_blob*);
    SIZE_T  (STDMETHODCALLTYPE* GetBufferSize)(vk_dxc_blob*);
} vk_dxc_blob_vt;
struct vk_dxc_blob { const vk_dxc_blob_vt* v; };

typedef struct vk_dxc_res vk_dxc_res;
typedef struct {
    HRESULT (STDMETHODCALLTYPE* QueryInterface)(vk_dxc_res*, REFIID, void**);
    ULONG   (STDMETHODCALLTYPE* AddRef)(vk_dxc_res*);
    ULONG   (STDMETHODCALLTYPE* Release)(vk_dxc_res*);
    HRESULT (STDMETHODCALLTYPE* GetStatus)(vk_dxc_res*, HRESULT*);
    HRESULT (STDMETHODCALLTYPE* GetResult)(vk_dxc_res*, vk_dxc_blob**);
    HRESULT (STDMETHODCALLTYPE* GetErrorBuffer)(vk_dxc_res*, vk_dxc_blob**);
} vk_dxc_res_vt;
struct vk_dxc_res { const vk_dxc_res_vt* v; };

typedef struct vk_dxc_comp vk_dxc_comp;
typedef struct {
    HRESULT (STDMETHODCALLTYPE* QueryInterface)(vk_dxc_comp*, REFIID, void**);
    ULONG   (STDMETHODCALLTYPE* AddRef)(vk_dxc_comp*);
    ULONG   (STDMETHODCALLTYPE* Release)(vk_dxc_comp*);
    HRESULT (STDMETHODCALLTYPE* Compile)(vk_dxc_comp*, const vk_dxc_buffer*, LPCWSTR*, UINT32,
                                         void*, REFIID, void**);
} vk_dxc_comp_vt;
struct vk_dxc_comp { const vk_dxc_comp_vt* v; };

typedef HRESULT (WINAPI* vk_dxc_create_fn)(REFCLSID, REFIID, LPVOID*);

static const GUID vk_clsid_dxc   = { 0x73e22d93, 0xe6ce, 0x47f3, { 0xb5, 0xbf, 0xf0, 0x66, 0x4f, 0x39, 0xc1, 0xb0 } };
static const GUID vk_iid_dxc3    = { 0x228B4687, 0x5A6A, 0x4730, { 0x90, 0x0C, 0x97, 0x02, 0xB2, 0x20, 0x3F, 0x54 } };
static const GUID vk_iid_dxcres  = { 0xCEDB484A, 0xD4E9, 0x445A, { 0xB9, 0x91, 0xCA, 0x21, 0xCA, 0x15, 0x7D, 0xC2 } };

static SRWLOCK            s_dxc_lock = SRWLOCK_INIT;
static volatile LONG      s_dxc_state = -1; /* -1 uninitialized, 0 failed, 1 ready */
static HMODULE            s_dxc_mod = NULL;
static vk_dxc_create_fn   s_dxc_create = NULL;
static char               s_dxc_path[MAX_PATH];
static __declspec(thread) vk_dxc_comp* t_vk_dxc = NULL;

static int vk_spirv_header_ok(const void* code, size_t size)
{
    if (!code || size < 20u || (size & 3u) != 0u)
        return 0;
    uint32_t magic = 0;
    memcpy(&magic, code, sizeof magic);
    return magic == RSX_VK_SPIRV_MAGIC;
}

static UINT32 vk_build_dxc_args(char stage, const wchar_t* entry_w, int strict,
                                LPCWSTR* args, UINT32 cap)
{
    static const LPCWSTR spaces[3] = { L"0", L"1", L"2" };
    const int is_vs = (stage == 'V' || stage == 'v');
    const int is_cs = (stage == 'C' || stage == 'c');
    const LPCWSTR b_shift = is_vs ? L"300" : L"0";
    const LPCWSTR t_shift = is_vs ? L"400" : L"100";
    const LPCWSTR s_shift = is_vs ? L"500" : L"200";
    UINT32 n = 0;
    (void)cap; /* cap >= 64; max args emitted is 46 */

    args[n++] = L"-spirv";
    args[n++] = L"-E";
    args[n++] = (entry_w && entry_w[0]) ? entry_w : L"main";
    args[n++] = L"-T";
    args[n++] = is_vs ? L"vs_6_0" : (is_cs ? L"cs_6_0" : L"ps_6_0");
    args[n++] = L"-HV";
    args[n++] = L"2018";
    args[n++] = L"-O3";
    args[n++] = L"-fvk-use-dx-layout";
    args[n++] = L"-fspv-target-env=vulkan1.2";
    if (is_vs)
        args[n++] = L"-fvk-support-nonzero-base-vertex";
    else if (!is_cs)   /* a pixel shader reads SV_Position.w as 1/w in Vulkan */
        args[n++] = L"-fvk-use-dx-position-w";
    if (strict && is_vs)
        args[n++] = L"-Gis";
    for (UINT32 i = 0; i < 3; i++) {
        args[n++] = L"-fvk-b-shift"; args[n++] = b_shift; args[n++] = spaces[i];
        args[n++] = L"-fvk-t-shift"; args[n++] = t_shift; args[n++] = spaces[i];
        args[n++] = L"-fvk-s-shift"; args[n++] = s_shift; args[n++] = spaces[i];
        if (is_cs) {
            args[n++] = L"-fvk-u-shift"; args[n++] = L"300"; args[n++] = spaces[i];
        }
    }
    return n;
}

/* Moves t20 and t21 of a vertex shader to RSX_VK_PULL_SET (OpDecorate, in place). */
static void vk_pull_buffers_apart(uint32_t* w, size_t size)
{
    const size_t n = size / 4u;
    uint32_t id[2] = {0, 0}, found = 0;
    for (int pass = 0; pass < 2; pass++)
        for (size_t i = 5; i < n; ) {
            const uint32_t len = w[i] >> 16, op = w[i] & 0xFFFFu;
            if (!len || len > n - i)
                return;
            if (op == 71u && len == 4u) {
                if (pass == 0 && w[i + 2] == 33u && found < 2u &&             /* Binding */
                    (w[i + 3] == RSX_VK_PULL_BINDING || w[i + 3] == RSX_VK_PULL_BINDING + 1u))
                    id[found++] = w[i + 1];
                else if (pass == 1 && w[i + 2] == 34u && w[i + 3] == 0u &&    /* DescriptorSet */
                         (w[i + 1] == id[0] || w[i + 1] == id[1]))
                    w[i + 3] = RSX_VK_PULL_SET;
            }
            i += len;
        }
}

static int vk_dxc_compile_with(vk_dxc_comp* comp, char stage, const char* entry,
                               const char* hlsl, size_t len, int strict,
                               void** out_spirv, size_t* out_size, char** out_err)
{
    wchar_t entry_w[64];
    LPCWSTR args[64];
    *out_spirv = NULL;
    *out_size = 0;
    if (out_err) *out_err = NULL;
    if (!comp || !hlsl || len == 0)
        return -1;

    entry_w[0] = 0;
    if (entry && entry[0]) {
        size_t k = 0;
        while (entry[k] && k + 1 < 64u) {
            entry_w[k] = (wchar_t)(unsigned char)entry[k];
            k++;
        }
        entry_w[k] = 0;
    }
    const UINT32 argc = vk_build_dxc_args(stage, entry_w, strict, args, 64u);
    const vk_dxc_buffer src = { hlsl, len, CP_UTF8 };
    vk_dxc_res* res = NULL;
    HRESULT hr = comp->v->Compile(comp, &src, args, argc, NULL, &vk_iid_dxcres, (void**)&res);
    if (FAILED(hr) || !res) {
        if (out_err) {
            char* msg = (char*)malloc(96);
            if (msg) snprintf(msg, 96, "IDxcCompiler3::Compile failed (hr=0x%08lX)", (unsigned long)hr);
            *out_err = msg;
        }
        return -1;
    }
    HRESULT st = E_FAIL;
    res->v->GetStatus(res, &st);
    if (FAILED(st)) {
        vk_dxc_blob* eb = NULL;
        if (out_err && SUCCEEDED(res->v->GetErrorBuffer(res, &eb)) && eb) {
            const SIZE_T es = eb->v->GetBufferSize(eb);
            if (es > 0) {
                char* msg = (char*)malloc(es + 1u);
                if (msg) {
                    memcpy(msg, eb->v->GetBufferPointer(eb), es);
                    msg[es] = 0;
                    *out_err = msg;
                }
            }
            eb->v->Release(eb);
        }
        res->v->Release(res);
        return -1;
    }
    vk_dxc_blob* b = NULL;
    res->v->GetResult(res, &b);
    res->v->Release(res);
    if (!b)
        return -1;
    const SIZE_T bs = b->v->GetBufferSize(b);
    const void* bp = b->v->GetBufferPointer(b);
    if (!vk_spirv_header_ok(bp, bs)) {
        b->v->Release(b);
        if (out_err) {
            char* msg = (char*)malloc(96);
            if (msg) snprintf(msg, 96, "DXC output is not valid SPIR-V (%zu bytes)", (size_t)bs);
            *out_err = msg;
        }
        return -1;
    }
    void* copy = malloc(bs);
    if (!copy) {
        b->v->Release(b);
        return -1;
    }
    memcpy(copy, bp, bs);
    b->v->Release(b);
    if (stage == 'V' || stage == 'v')
        vk_pull_buffers_apart((uint32_t*)copy, bs);
    *out_spirv = copy;
    *out_size = bs;
    return 0;
}

static int vk_try_dxc_dir(const char* dir)
{
    static const char probe_hlsl[] = "float4 main() : SV_Target { return float4(1,0,0,1); }";
    char dll_path[MAX_PATH];
    if (!dir || !dir[0])
        return 0;
    const int n = snprintf(dll_path, sizeof dll_path, "%s\\dxcompiler.dll", dir);
    if (n <= 0 || n >= (int)sizeof dll_path)
        return 0;
    if (GetFileAttributesA(dll_path) == INVALID_FILE_ATTRIBUTES)
        return 0;

    HMODULE mod = LoadLibraryExA(dll_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mod)
        return 0;
    vk_dxc_create_fn create = (vk_dxc_create_fn)(void*)GetProcAddress(mod, "DxcCreateInstance");
    if (!create) {
        FreeLibrary(mod);
        return 0;
    }
    vk_dxc_comp* comp = NULL;
    if (FAILED(create(&vk_clsid_dxc, &vk_iid_dxc3, (void**)&comp)) || !comp) {
        FreeLibrary(mod);
        return 0;
    }
    void* spv = NULL;
    size_t sz = 0;
    char* err = NULL;
    const int ok = vk_dxc_compile_with(comp, 'P', "main", probe_hlsl, sizeof(probe_hlsl) - 1u,
                                       0, &spv, &sz, &err) == 0;
    comp->v->Release(comp);
    free(spv);
    if (!ok) {
        VK_LOG("dxc: %s does not support SPIR-V (%s); trying next location\n",
               dll_path, err ? err : "probe failed");
        free(err);
        FreeLibrary(mod);
        return 0;
    }
    free(err);
    s_dxc_mod = mod;
    s_dxc_create = create;
    snprintf(s_dxc_path, sizeof s_dxc_path, "%s", dll_path);
    return 1;
}

int rsx_vk_shader_dxc_init(void)
{
    if (s_dxc_state >= 0)
        return s_dxc_state == 1 ? 0 : -1;
    AcquireSRWLockExclusive(&s_dxc_lock);
    if (s_dxc_state < 0) {
        char exe_dir[MAX_PATH] = {0};
        char own_dir[MAX_PATH + 8] = {0};
        char sdk_bin[MAX_PATH] = {0};
        if (GetModuleFileNameA(NULL, exe_dir, MAX_PATH) > 0) {
            char* slash = strrchr(exe_dir, '\\');
            if (slash) *slash = 0;
        }
        const char* sdk = getenv("VULKAN_SDK");
        if (sdk && sdk[0])
            snprintf(sdk_bin, sizeof sdk_bin, "%s\\Bin", sdk);
        /* the package's own: the dxcompiler.dll beside the exe is DirectX 12's */
        snprintf(own_dir, sizeof own_dir, "%s\\vulkan", exe_dir);

        const char* dirs[5] = {
            getenv("RSX_VULKAN_DXC_DIR"),
            own_dir,
            getenv("LD_PSO_DXC_DIR"),
            exe_dir,
            sdk_bin
        };
        int ok = 0;
        for (int i = 0; i < 5 && !ok; i++)
            ok = vk_try_dxc_dir(dirs[i]);
        if (ok) {
            VK_LOG("dxc: loaded %s (SPIR-V ready)\n", s_dxc_path);
        } else {
            VK_LOG("dxc: cannot start: no SPIR-V capable dxcompiler.dll found "
                   "(checked RSX_VULKAN_DXC_DIR, <exe dir>\\vulkan, LD_PSO_DXC_DIR, exe dir, VULKAN_SDK\\Bin)\n");
        }
        fflush(stderr);
        InterlockedExchange(&s_dxc_state, ok ? 1 : 0);
    }
    ReleaseSRWLockExclusive(&s_dxc_lock);
    return s_dxc_state == 1 ? 0 : -1;
}

int rsx_vk_shader_compile(char stage, const char* entry, const char* hlsl, size_t len,
                          int strict, void** out_spirv, size_t* out_size, char** out_err)
{
    if (!out_spirv || !out_size)
        return -1;
    *out_spirv = NULL;
    *out_size = 0;
    if (out_err) *out_err = NULL;
    if (rsx_vk_shader_dxc_init() != 0)
        return -1;
    if (!t_vk_dxc) {
        if (FAILED(s_dxc_create(&vk_clsid_dxc, &vk_iid_dxc3, (void**)&t_vk_dxc)) || !t_vk_dxc) {
            t_vk_dxc = NULL;
            return -1;
        }
    }
    return vk_dxc_compile_with(t_vk_dxc, stage, entry, hlsl, len, strict,
                               out_spirv, out_size, out_err);
}

void rsx_vk_shader_thread_release(void)
{
    if (t_vk_dxc) {
        t_vk_dxc->v->Release(t_vk_dxc);
        t_vk_dxc = NULL;
    }
}

/* ---------------------------------------------------------------------------
 * VkShaderModule creation and spirv-val.exe validation
 * -------------------------------------------------------------------------*/
int rsx_vk_shader_create_module(rsx_vk_device* vk, const void* spirv, size_t size,
                                VkShaderModule* out)
{
    if (!vk || !vk->device || !out)
        return -1;
    *out = VK_NULL_HANDLE;
    if (!vk_spirv_header_ok(spirv, size))
        return -1;
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = size,
        .pCode = (const uint32_t*)spirv,
    };
    VkResult r = vk->fn.vkCreateShaderModule(vk->device, &ci, NULL, out);
    if (r != VK_SUCCESS) {
        *out = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static const char* vk_find_spirv_val(void)
{
    static int checked = 0;
    static char path[MAX_PATH];
    if (!checked) {
        checked = 1;
        const char* sdk = getenv("VULKAN_SDK");
        if (sdk && sdk[0]) {
            const int n = snprintf(path, sizeof path, "%s\\Bin\\spirv-val.exe", sdk);
            if (n <= 0 || n >= (int)sizeof path ||
                GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
                path[0] = 0;
        }
    }
    return path[0] ? path : NULL;
}

static int vk_run_spirv_val(const char* tool, const void* spirv, size_t size,
                            const char* temp_dir, char* err_buf, size_t err_cap)
{
    char tmp[MAX_PATH];
    char cmd[MAX_PATH * 3];
    const char* dir = (temp_dir && temp_dir[0]) ? temp_dir : ".";
    const int tn = snprintf(tmp, sizeof tmp, "%s\\vk_spv_val_%lu_%lu.spv",
                            dir, (unsigned long)GetCurrentProcessId(),
                            (unsigned long)GetCurrentThreadId());
    if (tn <= 0 || tn >= (int)sizeof tmp) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "temp path too long");
        return -1;
    }
    FILE* f = fopen(tmp, "wb");
    if (!f || fwrite(spirv, 1, size, f) != size || fclose(f) != 0) {
        if (f) fclose(f);
        DeleteFileA(tmp);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "could not write temp spirv '%s'", tmp);
        return -1;
    }

    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        DeleteFileA(tmp);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "CreatePipe failed");
        return -1;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = INVALID_HANDLE_VALUE;

    snprintf(cmd, sizeof cmd,
             "\"%s\" --target-env vulkan1.2 --scalar-block-layout \"%s\"",
             tool, tmp);
    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                             NULL, NULL, &si, &pi);
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        DeleteFileA(tmp);
        if (err_buf && err_cap)
            snprintf(err_buf, err_cap, "CreateProcessA(spirv-val) failed (%lu)", GetLastError());
        return -1;
    }

    size_t got_total = 0;
    char chunk[512];
    DWORD got = 0;
    while (ReadFile(rd, chunk, sizeof chunk, &got, NULL) && got > 0) {
        if (err_buf && err_cap > 1 && got_total + 1 < err_cap) {
            size_t take = err_cap - 1 - got_total;
            if (take > (size_t)got) take = (size_t)got;
            memcpy(err_buf + got_total, chunk, take);
            got_total += take;
        }
    }
    if (err_buf && err_cap) err_buf[got_total] = 0;

    WaitForSingleObject(pi.hProcess, 30000);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(rd);
    DeleteFileA(tmp);

    if (exit_code != 0) {
        if (err_buf && err_cap && !err_buf[0])
            snprintf(err_buf, err_cap, "spirv-val exited with code %lu", (unsigned long)exit_code);
        return -1;
    }
    return 0;
}

int rsx_vk_shader_validate_spirv(rsx_vk_device* vk, const void* spirv, size_t size,
                                 const char* temp_dir, int* spirv_val_ran,
                                 char* err_buf, size_t err_cap)
{
    if (spirv_val_ran) *spirv_val_ran = 0;
    if (err_buf && err_cap) err_buf[0] = 0;
    if (!vk_spirv_header_ok(spirv, size)) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "bad SPIR-V header (%zu bytes)", size);
        return -1;
    }
    const LONG v_before = vk->validation_errors;
    VkShaderModule mod = VK_NULL_HANDLE;
    if (rsx_vk_shader_create_module(vk, spirv, size, &mod) != 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "vkCreateShaderModule failed");
        return -1;
    }
    vk->fn.vkDestroyShaderModule(vk->device, mod, NULL);
    if (vk->validation_errors != v_before) {
        if (err_buf && err_cap)
            snprintf(err_buf, err_cap, "Vulkan validation reported %ld error(s) during vkCreateShaderModule",
                     (long)(vk->validation_errors - v_before));
        return -1;
    }
    const char* tool = vk_find_spirv_val();
    if (tool) {
        if (spirv_val_ran) *spirv_val_ran = 1;
        if (vk_run_spirv_val(tool, spirv, size, temp_dir, err_buf, err_cap) != 0)
            return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Startup smoke test and captured HLSL directory validation
 * -------------------------------------------------------------------------*/

static char* vk_read_text_file(const char* path, size_t* out_len)
{
    *out_len = 0;
    FILE* f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 4 * 1024 * 1024) {
        fclose(f);
        return NULL;
    }
    char* buf = (char*)malloc((size_t)n + 1u);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    buf[n] = 0;
    *out_len = (size_t)n;
    return buf;
}

static void vk_strip_newlines(char* s)
{
    if (!s) return;
    for (; *s; s++) {
        if (*s == '\r' || *s == '\n')
            *s = ' ';
    }
}

typedef struct {
    int total;
    int ok;
    int strict_total;
    int strict_ok;
    int rewrite_total;
    int rewrite_ok;
    int cache_ok;
    int spirv_val_used;
    int failures;
} vk_stage_stats;

static int vk_test_one_shader(rsx_vk_device* vk, const rsx_vk_shader_hooks* hooks,
                              char stage, const char* label, const char* src, size_t len,
                              int strict, int do_cache, const char* cache_dir,
                              SRWLOCK* sync_lock, int* spirv_val_used)
{
    void* spv = NULL;
    size_t spv_sz = 0;
    char* cerr = NULL;
    char verr[512];

    if (hooks->compile(stage, src, len, strict, &spv, &spv_sz, &cerr) != 0 || !spv) {
        vk_strip_newlines(cerr);
        if (sync_lock) AcquireSRWLockExclusive(sync_lock);
        VK_LOG("shader test: FAIL [%c%s] %s: compile: %.320s\n",
               stage, strict ? "-strict" : "", label, cerr ? cerr : "no diagnostic");
        if (sync_lock) ReleaseSRWLockExclusive(sync_lock);
        free(cerr);
        free(spv);
        return -1;
    }
    free(cerr);

    int ran_val = 0;
    if (rsx_vk_shader_validate_spirv(vk, spv, spv_sz, cache_dir, &ran_val, verr, sizeof verr) != 0) {
        vk_strip_newlines(verr);
        if (sync_lock) AcquireSRWLockExclusive(sync_lock);
        VK_LOG("shader test: FAIL [%c%s] %s: validate: %.320s\n",
               stage, strict ? "-strict" : "", label, verr);
        if (sync_lock) ReleaseSRWLockExclusive(sync_lock);
        free(spv);
        return -1;
    }
    if (ran_val && spirv_val_used) *spirv_val_used = 1;

    if (do_cache && hooks->cache_roundtrip) {
        verr[0] = 0;
        const int cache_rc = hooks->cache_roundtrip(stage, src, len, strict, spv, spv_sz, verr, sizeof verr);
        if (cache_rc != 0) {
            vk_strip_newlines(verr);
            if (sync_lock) AcquireSRWLockExclusive(sync_lock);
            VK_LOG("shader test: FAIL [%c%s] %s: cache: %.320s\n",
                   stage, strict ? "-strict" : "", label, verr[0] ? verr : "roundtrip mismatch");
            if (sync_lock) ReleaseSRWLockExclusive(sync_lock);
            free(spv);
            return -1;
        }
    }
    free(spv);
    return 0;
}

static int vk_run_smoke_test(rsx_vk_device* vk, const rsx_vk_shader_hooks* hooks,
                             const char* cache_dir, int* spirv_val_used)
{
    /* Exercises spaces 0, 1 and 2 + cbuffer scalar layout + SV_VertexID (nonzero base vertex). */
    static const char smoke_vs[] =
        "cbuffer VPConst : register(b0) { float4 m[4]; float s; float3 pad; };\n"
        "Texture2D vtex0 : register(t0);\n"
        "SamplerState vsmp0 : register(s0);\n"
        "struct VSOut { float4 pos : SV_Position; float4 uv : TEXCOORD0; };\n"
        "VSOut main(uint id : SV_VertexID) {\n"
        "    VSOut o; o.pos = m[id & 3u] * s + vtex0.SampleLevel(vsmp0, float2(0.5, 0.5), 0);\n"
        "    o.uv = float4(0.5, 0.5, 0.5, 1.0); return o;\n"
        "}\n";
    static const char smoke_ps[] =
        "cbuffer PSConst : register(b1) { float4 tint; float scale; };\n"
        "Texture2D tex2d[16] : register(t0, space0);\n"
        "TextureCube texcube[16] : register(t0, space1);\n"
        "Texture3D tex3d[16] : register(t0, space2);\n"
        "SamplerState smp[16] : register(s0, space0);\n"
        "struct PSIn { float4 pos : SV_POSITION; float4 uv : TEXCOORD0; };\n"
        "float4 main(PSIn i) : SV_TARGET {\n"
        "    float4 a = tex2d[0].Sample(smp[0], i.uv.xy);\n"
        "    float4 b = texcube[1].Sample(smp[1], i.uv.xyz);\n"
        "    float4 c = tex3d[2].Sample(smp[2], i.uv.xyz);\n"
        "    return (a + b + c) * tint * scale;\n"
        "}\n";
    int fails = 0;
    if (vk_test_one_shader(vk, hooks, 'V', "smoke_vs", smoke_vs, sizeof(smoke_vs) - 1u,
                           0, 1, cache_dir, NULL, spirv_val_used) != 0)
        fails++;
    if (vk_test_one_shader(vk, hooks, 'P', "smoke_ps", smoke_ps, sizeof(smoke_ps) - 1u,
                           0, 1, cache_dir, NULL, spirv_val_used) != 0)
        fails++;
    return fails;
}

typedef struct {
    rsx_vk_device*             vk;
    const rsx_vk_shader_hooks* hooks;
    const char*                dir;
    const char*                cache_dir;
    char                       stage;
    char**                     names;
    size_t                     count;
    volatile LONG              next_idx;
    SRWLOCK                    sync_lock;
    vk_stage_stats*            st;
} vk_dir_work;

static void vk_run_one_dir_file(vk_dir_work* w, size_t i)
{
    char full[MAX_PATH * 2];
    vk_stage_stats loc = {0};
    snprintf(full, sizeof full, "%s\\%s", w->dir, w->names[i]);
    size_t len = 0;
    char* src = vk_read_text_file(full, &len);
    loc.total = 1;
    if (!src) {
        AcquireSRWLockExclusive(&w->sync_lock);
        VK_LOG("shader test: FAIL [%c] %s: unreadable file\n", w->stage, w->names[i]);
        w->st->total += 1;
        w->st->failures += 1;
        ReleaseSRWLockExclusive(&w->sync_lock);
        return;
    }

    if (vk_test_one_shader(w->vk, w->hooks, w->stage, w->names[i], src, len, 0, 1,
                           w->cache_dir, &w->sync_lock, &loc.spirv_val_used) == 0) {
        loc.ok++;
        loc.cache_ok++;
    } else {
        loc.failures++;
    }

    /* Vertex shaders used for depth-exact passes are rewritten with precise + -Gis. */
    if (w->stage == 'V' && w->hooks->rewrite_vs_strict) {
        char* strict_src = w->hooks->rewrite_vs_strict(src, len);
        const char* use_src = strict_src ? strict_src : src;
        const size_t use_len = strict_src ? strlen(strict_src) : len;
        loc.strict_total++;
        if (vk_test_one_shader(w->vk, w->hooks, 'V', w->names[i], use_src, use_len, 1, 1,
                               w->cache_dir, &w->sync_lock, &loc.spirv_val_used) == 0) {
            loc.strict_ok++;
        } else {
            loc.failures++;
        }
        free(strict_src);
    }

    /* Pixel shaders also go through ld_fxc_regs_text in ld_shader_get when enabled. */
    if (w->stage == 'P' && w->hooks->rewrite_ps_regs) {
        char* reg_src = w->hooks->rewrite_ps_regs(src, len);
        if (reg_src) {
            loc.rewrite_total++;
            if (vk_test_one_shader(w->vk, w->hooks, 'P', w->names[i], reg_src, strlen(reg_src), 0, 0,
                                   w->cache_dir, &w->sync_lock, &loc.spirv_val_used) == 0) {
                loc.rewrite_ok++;
            } else {
                loc.failures++;
            }
            free(reg_src);
        }
    }

    free(src);

    AcquireSRWLockExclusive(&w->sync_lock);
    w->st->total += loc.total;
    w->st->ok += loc.ok;
    w->st->strict_total += loc.strict_total;
    w->st->strict_ok += loc.strict_ok;
    w->st->rewrite_total += loc.rewrite_total;
    w->st->rewrite_ok += loc.rewrite_ok;
    w->st->cache_ok += loc.cache_ok;
    w->st->failures += loc.failures;
    if (loc.spirv_val_used) w->st->spirv_val_used = 1;
    ReleaseSRWLockExclusive(&w->sync_lock);
}

static DWORD WINAPI vk_dir_worker(void* arg)
{
    vk_dir_work* w = (vk_dir_work*)arg;
    for (;;) {
        const LONG idx = InterlockedIncrement(&w->next_idx) - 1;
        if (idx < 0 || (size_t)idx >= w->count)
            break;
        vk_run_one_dir_file(w, (size_t)idx);
    }
    rsx_vk_shader_thread_release();
    return 0;
}

static int vk_str_cmp(const void* a, const void* b)
{
    const char* const* sa = (const char* const*)a;
    const char* const* sb = (const char* const*)b;
    return strcmp(*sa, *sb);
}

static void vk_run_dir_stage(rsx_vk_device* vk, const rsx_vk_shader_hooks* hooks,
                             const char* dir, char stage, const char* pattern,
                             const char* cache_dir, vk_stage_stats* st)
{
    char search[MAX_PATH * 2];
    snprintf(search, sizeof search, "%s\\%s", dir, pattern);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(search, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;

    size_t cap = 128, count = 0;
    char** names = (char**)malloc(cap * sizeof(char*));
    if (!names) {
        FindClose(h);
        return;
    }
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        if (count == cap) {
            cap *= 2u;
            char** grown = (char**)realloc(names, cap * sizeof(char*));
            if (!grown) break;
            names = grown;
        }
        names[count] = _strdup(fd.cFileName);
        if (names[count]) count++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);

    if (count > 1)
        qsort(names, count, sizeof(char*), vk_str_cmp);

    /* Pre-initialize one-time lookups on the main thread before worker threads start. */
    (void)vk_find_spirv_val();
    if (stage == 'P' && hooks->rewrite_ps_regs)
        free(hooks->rewrite_ps_regs("", 0));

    vk_dir_work w;
    memset(&w, 0, sizeof w);
    w.vk = vk;
    w.hooks = hooks;
    w.dir = dir;
    w.cache_dir = cache_dir;
    w.stage = stage;
    w.names = names;
    w.count = count;
    InitializeSRWLock(&w.sync_lock);
    w.st = st;

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    DWORD n_threads = si.dwNumberOfProcessors;
    if (n_threads < 1) n_threads = 1;
    if (n_threads > 8) n_threads = 8;
    if ((size_t)n_threads > count) n_threads = (DWORD)count;

    HANDLE threads[8];
    DWORD spawned = 0;
    for (DWORD t = 1; t < n_threads; t++) {
        HANDLE th = CreateThread(NULL, 0, vk_dir_worker, &w, 0, NULL);
        if (th) threads[spawned++] = th;
    }
    /* Main thread also processes work items. */
    for (;;) {
        const LONG idx = InterlockedIncrement(&w.next_idx) - 1;
        if (idx < 0 || (size_t)idx >= w.count)
            break;
        vk_run_one_dir_file(&w, (size_t)idx);
    }
    if (spawned > 0) {
        WaitForMultipleObjects(spawned, threads, TRUE, INFINITE);
        for (DWORD t = 0; t < spawned; t++)
            CloseHandle(threads[t]);
    }

    for (size_t i = 0; i < count; i++)
        free(names[i]);
    free(names);
}

int rsx_vk_shader_test(rsx_vk_device* vk, const rsx_vk_shader_hooks* hooks)
{
    if (!vk || !hooks || !hooks->compile)
        return -1;
    if (rsx_vk_shader_dxc_init() != 0)
        return -1;

    const char* cache_dir = hooks->cache_dir ? hooks->cache_dir() : NULL;
    const LONG v_before = vk->validation_errors;
    const ULONGLONG t0 = GetTickCount64();
    int spirv_val_used = 0;

    const int smoke_fails = vk_run_smoke_test(vk, hooks, cache_dir, &spirv_val_used);
    if (smoke_fails > 0) {
        VK_LOG("shader test: FAILED smoke test (%d failure(s)) on %s\n",
               smoke_fails, vk->props.deviceName);
        fflush(stderr);
        return -1;
    }

    const char* dir = getenv("RSX_VULKAN_SHADER_TEST");
    if (!dir || !dir[0]) {
        VK_LOG("shader test: smoke PASSED on %s (cache='%s', spirv-val=%s, %llu ms)\n",
               vk->props.deviceName, cache_dir ? cache_dir : "(disabled)",
               spirv_val_used ? "yes" : "no",
               (unsigned long long)(GetTickCount64() - t0));
        fflush(stderr);
        return 0;
    }

    vk_stage_stats vs = {0}, ps = {0};
    vk_run_dir_stage(vk, hooks, dir, 'V', "vs_*.hlsl", cache_dir, &vs);
    vk_run_dir_stage(vk, hooks, dir, 'P', "ps_*.hlsl", cache_dir, &ps);
    if (vs.spirv_val_used || ps.spirv_val_used)
        spirv_val_used = 1;

    const int total_fails = vs.failures + ps.failures;
    const LONG v_errs = vk->validation_errors - v_before;
    const ULONGLONG elapsed_ms = GetTickCount64() - t0;

    VK_LOG("shader test: dir='%s' cache='%s' spirv-val=%s\n",
           dir, cache_dir ? cache_dir : "(disabled)", spirv_val_used ? "yes" : "no");
    VK_LOG("shader test: VS %d/%d (strict %d/%d), PS %d/%d (regs-rewrite %d/%d), "
           "cache-roundtrip %d/%d, failures=%d, validation-errors=%ld, %llu ms\n",
           vs.ok, vs.total, vs.strict_ok, vs.strict_total,
           ps.ok, ps.total, ps.rewrite_ok, ps.rewrite_total,
           vs.cache_ok + ps.cache_ok, vs.total + ps.total,
           total_fails, (long)v_errs, (unsigned long long)elapsed_ms);

    if (vs.total == 0 && ps.total == 0) {
        VK_LOG("shader test: FAILED, no vs_*.hlsl or ps_*.hlsl files found in '%s'\n", dir);
        fflush(stderr);
        return -1;
    }
    if (total_fails > 0 || v_errs > 0) {
        VK_LOG("shader test: FAILED on %s (%d failures, %ld validation errors)\n",
               vk->props.deviceName, total_fails, (long)v_errs);
        fflush(stderr);
        return -1;
    }
    VK_LOG("shader test: PASSED on %s\n", vk->props.deviceName);
    fflush(stderr);
    return 0;
}
