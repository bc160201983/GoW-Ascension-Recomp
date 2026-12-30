/*
 * ps3recomp - Vulkan stand-ins for DirectX 12: shader compiling, root
 * signatures, pipelines and descriptor sets. See rsx_vk_dx_int.h.
 *
 * A pipeline's layout comes from what its SPIR-V declares. Each binding number
 * is turned back into a DirectX register (the shifts of rsx_vk_shader.c) and
 * looked up in the root signature, so every root signature of the renderer
 * works. Equal layouts are made once; their contents are their identity in the
 * pipeline cache.
 */
#include "rsx_vk_dx_int.h"
#include "rsx_vk_shader.h"

#define DX_MAX_DESCRIPTORS 128u  /* images and samplers of one pipeline */
#define DX_SET_CACHE_SLOTS 2048u
#define DX_SET_CACHE_ARENA 65536u
#define DX_SET_KEY_MAX     576u
#define DX_UBO_DYN_CAP     65536u
/* What a root SRV with a moving offset shows of its buffer. No pulled draw is larger (gpdirect refuses more than a
 * quarter of its 256 MB ring); nearer to the end than this, the exact rest is shown by a set of its own. */
#define DX_SSBO_DYN_CAP    RSX_VK_ROOT_VIEW_BYTES

typedef struct dx_set_slot {
    uint64_t        hash;
    VkDescriptorSet set;
    uint32_t        gen;
    uint32_t        key_off;
    uint16_t        key_words;
} dx_set_slot;

typedef struct dx_set_cache {
    dx_set_slot slots[DX_SET_CACHE_SLOTS];
    uint64_t    arena[DX_SET_CACHE_ARENA];
    uint32_t    arena_used;
} dx_set_cache;

static ID3D12RootSignatureVtbl s_root_vt;
static ID3D12PipelineStateVtbl s_pso_vt;
static SRWLOCK                 s_layout_lock;   /* guards s_layouts */
static dx_layout*              s_layouts;
static __declspec(thread) int  t_depth_bounds;

/* ---- D3DCompile ---------------------------------------------------------- */
static HRESULT dx_blob(const void* data, size_t size, ID3DBlob** out)
{
    ID3DBlob* b = NULL;
    const HRESULT hr = D3DCreateBlob(size, &b);
    if (FAILED(hr))
        return hr;
    memcpy(b->lpVtbl->GetBufferPointer(b), data, size);
    *out = b;
    return S_OK;
}

HRESULT rsx_vk_dx_d3dcompile(const void* src, SIZE_T len, const char* name, const D3D_SHADER_MACRO* defines,
                             ID3DInclude* include, const char* entry, const char* target,
                             UINT flags1, UINT flags2, ID3DBlob** code, ID3DBlob** errors)
{
    if (!dx.vk)
        return D3DCompile(src, len, name, defines, include, entry, target, flags1, flags2, code, errors);
    if (errors)
        *errors = NULL;
    if (!src || !target || !code)
        return E_INVALIDARG;
    *code = NULL;
    if ((defines && defines[0].Name) || include) {
        DX_NOT_DONE("D3DCompile with macros or includes (%s)\n", name ? name : "?");
        return E_NOTIMPL;
    }
    const char stage = target[0] == 'v' ? 'V' : target[0] == 'p' ? 'P' : target[0] == 'c' ? 'C' : 0;
    if (!stage) {
        DX_NOT_DONE("D3DCompile target %s\n", target);
        return E_NOTIMPL;
    }
    while (len && !((const char*)src)[len - 1u])
        len--;
    void* spv = NULL;
    size_t size = 0;
    char* why = NULL;
    if (rsx_vk_shader_compile(stage, entry, (const char*)src, len,
                              (flags1 & D3DCOMPILE_IEEE_STRICTNESS) != 0, &spv, &size, &why)) {
        const char* text = why ? why : "no SPIR-V compiler, or it gave no reason";
        if (errors)
            dx_blob(text, strlen(text) + 1u, errors);
        else
            DX_LOG("shader %s: %s\n", name ? name : "?", text);
        free(why);
        return E_FAIL;
    }
    const HRESULT hr = dx_blob(spv, size, code);
    free(spv);
    free(why);
    return hr;
}

/* ---- root signatures ----------------------------------------------------- */
static HRESULT STDMETHODCALLTYPE root_query(ID3D12RootSignature* self, REFIID riid, void** out)
{
    if (!out)
        return E_POINTER;
    if (!IsEqualGUID(riid, &IID_IUnknown) && !IsEqualGUID(riid, &IID_ID3D12RootSignature)) {
        *out = NULL;
        return E_NOINTERFACE;
    }
    InterlockedIncrement(&((dx_rootsig*)self)->ref);
    *out = self;
    return S_OK;
}

static ULONG STDMETHODCALLTYPE root_addref(ID3D12RootSignature* self)
{
    return (ULONG)InterlockedIncrement(&((dx_rootsig*)self)->ref);
}

static ULONG STDMETHODCALLTYPE root_release(ID3D12RootSignature* self)
{
    dx_rootsig* r = (dx_rootsig*)self;
    const LONG n = InterlockedDecrement(&r->ref);
    if (n)
        return (ULONG)n;
    r->parsed->lpVtbl->Release(r->parsed);
    free(r);
    return 0;
}

HRESULT dx_rootsig_create(const void* blob, SIZE_T size, dx_rootsig** out)
{
    *out = NULL;
    dx_rootsig* r = (dx_rootsig*)calloc(1, sizeof *r);
    if (!r)
        return E_OUTOFMEMORY;
    const HRESULT hr = D3D12CreateRootSignatureDeserializer(blob, size, &IID_ID3D12RootSignatureDeserializer,
                                                            (void**)&r->parsed);
    if (FAILED(hr)) {
        DX_LOG("a root signature could not be read (0x%08lX)\n", (unsigned long)hr);
        free(r);
        return hr;
    }
    r->desc = r->parsed->lpVtbl->GetRootSignatureDesc(r->parsed);
    if (r->desc->NumParameters > DX_MAX_PARAMS) {
        DX_NOT_DONE("root signatures with %u parameters\n", r->desc->NumParameters);
        r->parsed->lpVtbl->Release(r->parsed);
        free(r);
        return E_NOTIMPL;
    }
    r->lpVtbl = &s_root_vt;
    r->ref = 1;
    *out = r;
    return S_OK;
}

/* ---- from a SPIR-V binding to the root signature ------------------------- */

/* The DirectX register of a binding: the shifts of rsx_vk_shader.c. */
static void dx_register(VkShaderStageFlags stage, uint32_t binding,
                        D3D12_DESCRIPTOR_RANGE_TYPE* cls, uint32_t* reg)
{
    uint32_t b = 0, t = 100, s = 200, u = UINT32_MAX;
    if (stage == VK_SHADER_STAGE_VERTEX_BIT) { b = 300; t = 400; s = 500; }
    if (stage == VK_SHADER_STAGE_COMPUTE_BIT) u = 300;
    if (binding >= u)      { *cls = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;     *reg = binding - u; }
    else if (binding >= s) { *cls = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; *reg = binding - s; }
    else if (binding >= t) { *cls = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;     *reg = binding - t; }
    else                   { *cls = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;     *reg = binding - b; }
}

static int dx_fits(VkDescriptorType type, D3D12_DESCRIPTOR_RANGE_TYPE cls)
{
    switch (type) {
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: return cls == D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    case VK_DESCRIPTOR_TYPE_SAMPLER:        return cls == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:  return cls == D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:  return cls == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: return cls == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ||
                                                   cls == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    default: return 0;
    }
}

static int dx_visible(D3D12_SHADER_VISIBILITY v, VkShaderStageFlags stage)
{
    return v == D3D12_SHADER_VISIBILITY_ALL ||
           (v == D3D12_SHADER_VISIBILITY_VERTEX && stage == VK_SHADER_STAGE_VERTEX_BIT) ||
           (v == D3D12_SHADER_VISIBILITY_PIXEL && stage == VK_SHADER_STAGE_FRAGMENT_BIT);
}

static VkSampler dx_static_sampler(const D3D12_ROOT_SIGNATURE_DESC* rs, VkShaderStageFlags stage,
                                   uint32_t space, uint32_t reg)
{
    for (UINT i = 0; i < rs->NumStaticSamplers; i++) {
        const D3D12_STATIC_SAMPLER_DESC* s = &rs->pStaticSamplers[i];
        if (s->ShaderRegister != reg || s->RegisterSpace != space || !dx_visible(s->ShaderVisibility, stage))
            continue;
        float border[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        if (s->BorderColor == D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK)
            border[3] = 0.0f;
        else if (s->BorderColor == D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE)
            border[0] = border[1] = border[2] = 1.0f;
        return dx_sampler(s->Filter, s->AddressU, s->AddressV, s->AddressW, s->MaxAnisotropy,
                          s->ComparisonFunc, s->MipLODBias, s->MinLOD, s->MaxLOD, border);
    }
    return VK_NULL_HANDLE;
}

/* Fills where b's descriptors come from. 0: found. */
static int dx_source(const D3D12_ROOT_SIGNATURE_DESC* rs, VkShaderStageFlags stage,
                     D3D12_DESCRIPTOR_RANGE_TYPE cls, uint32_t space, uint32_t reg, dx_binding* b)
{
    const int buffer = b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                       b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    for (UINT i = 0; i < rs->NumParameters; i++) {
        const D3D12_ROOT_PARAMETER* p = &rs->pParameters[i];
        if (!dx_visible(p->ShaderVisibility, stage))
            continue;
        if (p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            UINT next = 0;
            for (UINT r = 0; r < p->DescriptorTable.NumDescriptorRanges; r++) {
                const D3D12_DESCRIPTOR_RANGE* g = &p->DescriptorTable.pDescriptorRanges[r];
                const UINT at = g->OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
                              ? next : g->OffsetInDescriptorsFromTableStart;
                next = at + g->NumDescriptors;
                if (g->RangeType != cls || g->RegisterSpace != space || reg < g->BaseShaderRegister ||
                    (uint64_t)reg + b->count > (uint64_t)g->BaseShaderRegister + g->NumDescriptors)
                    continue;
                if (cls == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
                    DX_NOT_DONE("constant buffers in descriptor tables\n");
                    return -1;
                }
                b->param = (uint8_t)i;
                b->table_at = at + (reg - g->BaseShaderRegister);
                return 0;
            }
        } else if (p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            if (cls == D3D12_DESCRIPTOR_RANGE_TYPE_CBV && b->count == 1 && p->Constants.ShaderRegister == reg &&
                p->Constants.RegisterSpace == space && p->Constants.Num32BitValues <= DX_MAX_CONST) {
                b->param = (uint8_t)i;
                b->root = 2;
                b->table_at = p->Constants.Num32BitValues;
                return 0;
            }
        } else {
            const D3D12_DESCRIPTOR_RANGE_TYPE has =
                p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV
              : p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV
              : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            if (buffer && has == cls && b->count == 1 && p->Descriptor.ShaderRegister == reg &&
                p->Descriptor.RegisterSpace == space) {
                b->param = (uint8_t)i;
                b->root = 1;
                return 0;
            }
        }
    }
    if (cls == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
        b->sampler = dx_static_sampler(rs, stage, space, reg);
        for (uint32_t e = 1; b->sampler && e < b->count; e++)
            if (dx_static_sampler(rs, stage, space, reg + e) != b->sampler) {
                DX_NOT_DONE("an array of different static samplers\n");
                return -1;
            }
        if (b->sampler) {
            b->param = 0xFF;
            return 0;
        }
    }
    return -1;
}

/* Adds the bindings of one shader stage to l. */
static int dx_collect(dx_layout* l, const D3D12_ROOT_SIGNATURE_DESC* rs, const rsx_vk_reflect* r,
                      VkShaderStageFlags stage)
{
    if (r->unsupported) {
        DX_NOT_DONE("a shader with texel buffers, 1D or array textures, or unsized arrays\n");
        return -1;
    }
    for (uint32_t i = 0; i < r->n_res; i++) {
        const rsx_vk_resource* x = &r->res[i];
        D3D12_DESCRIPTOR_RANGE_TYPE cls;
        uint32_t reg;
        if (l->n == DX_MAX_BINDINGS || x->set >= DX_MAX_SETS) {
            DX_LOG("pipeline: too many bindings or register spaces\n");
            return -1;
        }
        dx_register(stage, x->binding, &cls, &reg);
        dx_binding* b = &l->b[l->n];
        b->binding = (uint16_t)x->binding;
        b->count = (uint16_t)x->count;
        b->set = (uint8_t)x->set;
        b->dim = (uint8_t)x->dim;
        b->type = x->type;
        b->stages = stage;
        const uint32_t space = x->set == RSX_VK_PULL_SET ? 0u : x->set;   /* t20, t21: moved there from space0 */
        if (!dx_fits(x->type, cls) || dx_source(rs, stage, cls, space, reg, b)) {
            DX_LOG("pipeline: the root signature has nothing for set %u binding %u (%s shader)\n",
                   x->set, x->binding, stage == VK_SHADER_STAGE_VERTEX_BIT ? "vertex"
                   : stage == VK_SHADER_STAGE_FRAGMENT_BIT ? "pixel" : "compute");
            return -1;
        }
        l->n++;
    }
    return 0;
}

/* ---- layouts ------------------------------------------------------------- */
static void dx_layout_destroy(dx_layout* l)
{
    if (l->layout)
        dx.vk->fn.vkDestroyPipelineLayout(dx.vk->device, l->layout, NULL);
    for (uint32_t s = 0; s < l->n_sets; s++)
        if (l->sets[s])
            dx.vk->fn.vkDestroyDescriptorSetLayout(dx.vk->device, l->sets[s], NULL);
    free(l);
}

/* RSX_VK_SSBO_DYN=0: root SRVs / UAVs written into a new set for every draw (for comparisons). */
static uint32_t dx_ssbo_dyn_max(void)
{
    const char* e = getenv("RSX_VK_SSBO_DYN");
    return e && *e == '0' ? 0u : dx.vk->props.limits.maxDescriptorSetStorageBuffersDynamic;
}

static int dx_layout_make(dx_layout* l)
{
    uint32_t total = 0;
    for (uint32_t i = 0; i < l->n; i++) {
        const dx_binding* b = &l->b[i];
        if (b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER &&
            b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC &&
            b->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC &&
            b->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
            total += b->count;
        if (b->set + 1u > l->n_sets)
            l->n_sets = b->set + 1u;
    }
    if (total > DX_MAX_DESCRIPTORS) {
        DX_NOT_DONE("pipelines with %u images and samplers\n", total);
        return -1;
    }
    for (uint32_t s = 0; s < l->n_sets; s++) {
        VkDescriptorSetLayoutBinding vb[DX_MAX_BINDINGS];
        VkSampler fixed[DX_MAX_DESCRIPTORS];
        uint32_t n = 0, m = 0;
        l->set_start[s] = (uint8_t)l->n;
        l->set_end[s] = (uint8_t)l->n;
        for (uint32_t i = 0; i < l->n; i++) {
            const dx_binding* b = &l->b[i];
            if (b->set != s)
                continue;
            if (b->param < DX_MAX_PARAMS)
                l->params[s] |= 1u << b->param;
            if (!n)
                l->set_start[s] = (uint8_t)i;
            l->set_end[s] = (uint8_t)(i + 1u);
            vb[n] = (VkDescriptorSetLayoutBinding){ b->binding, b->type, b->count, b->stages, NULL };
            if (b->sampler) {
                vb[n].pImmutableSamplers = &fixed[m];
                for (uint32_t e = 0; e < b->count; e++)
                    fixed[m++] = b->sampler;
            }
            n++;
        }
        const VkDescriptorSetLayoutCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = n, .pBindings = vb };
        if (dx.vk->fn.vkCreateDescriptorSetLayout(dx.vk->device, &ci, NULL, &l->sets[s]) != VK_SUCCESS)
            return -1;
    }
    const VkPipelineLayoutCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = l->n_sets, .pSetLayouts = l->sets };
    return dx.vk->fn.vkCreatePipelineLayout(dx.vk->device, &ci, NULL, &l->layout) == VK_SUCCESS ? 0 : -1;
}

/* Takes want (zeroed, then filled) and returns the one layout with its contents. */
static const dx_layout* dx_layout_get(dx_layout* want)
{
    /* By set and binding, so the order in the shader does not matter. */
    for (uint32_t i = 1; i < want->n; i++) {
        dx_binding one;
        memcpy(&one, &want->b[i], sizeof one);
        const uint32_t key = (uint32_t)one.set << 16 | one.binding;
        uint32_t j = i;
        for (; j && ((uint32_t)want->b[j - 1].set << 16 | want->b[j - 1].binding) > key; j--)
            memcpy(&want->b[j], &want->b[j - 1], sizeof one);
        memcpy(&want->b[j], &one, sizeof one);
    }
    /* Root CBVs and root constants become UNIFORM_BUFFER_DYNAMIC, root SRVs / UAVs STORAGE_BUFFER_DYNAMIC
     * (DX_SSBO_DYN_CAP: never less than a draw needs). Done before hashing/dedup so layout->id and s_layouts
     * match deterministically. */
    uint32_t dyn_in_set[DX_MAX_SETS] = {0};
    const uint32_t lim_dyn = dx.vk->props.limits.maxDescriptorSetUniformBuffersDynamic;
    const uint32_t max_dyn = lim_dyn < DX_MAX_DYN_OFF ? lim_dyn : DX_MAX_DYN_OFF;
    for (uint32_t i = 0; i < want->n; i++) {
        dx_binding* b = &want->b[i];
        if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->root && b->count == 1 &&
            dyn_in_set[b->set] < max_dyn) {
            b->type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            dyn_in_set[b->set]++;
        }
    }
    uint32_t dyn_ssbo = 0;   /* this limit is per pipeline layout */
    for (uint32_t i = 0; i < want->n; i++) {
        dx_binding* b = &want->b[i];
        if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && b->root && b->count == 1 &&
            dyn_in_set[b->set] < DX_MAX_DYN_OFF &&
            dyn_ssbo < dx_ssbo_dyn_max()) {
            b->type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
            dyn_in_set[b->set]++;
            dyn_ssbo++;
        }
    }
    const uint8_t* bytes = (const uint8_t*)want->b;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < want->n * sizeof *want->b; i++) {
        h ^= bytes[i];
        h *= 1099511628211ull;
    }
    want->id = h ? h : 1ull;

    const dx_layout* found = NULL;
    AcquireSRWLockExclusive(&s_layout_lock);
    for (const dx_layout* l = s_layouts; l && !found; l = l->next)
        if (l->n == want->n && !memcmp(l->b, want->b, want->n * sizeof *want->b))
            found = l;
    if (found) {
        free(want);
    } else if (dx_layout_make(want)) {
        DX_LOG("a pipeline layout could not be made\n");
        dx_layout_destroy(want);
    } else {
        want->next = s_layouts;
        s_layouts = want;
        found = want;
    }
    ReleaseSRWLockExclusive(&s_layout_lock);
    return found;
}

void dx_shader_shutdown(void)
{
    AcquireSRWLockExclusive(&s_layout_lock);
    while (s_layouts) {
        dx_layout* l = s_layouts;
        s_layouts = l->next;
        dx_layout_destroy(l);
    }
    ReleaseSRWLockExclusive(&s_layout_lock);
}

/* ---- pipelines ----------------------------------------------------------- */
static HRESULT STDMETHODCALLTYPE pso_query(ID3D12PipelineState* self, REFIID riid, void** out)
{
    if (!out)
        return E_POINTER;
    if (!IsEqualGUID(riid, &IID_IUnknown) && !IsEqualGUID(riid, &IID_ID3D12PipelineState)) {
        *out = NULL;
        return E_NOINTERFACE;
    }
    InterlockedIncrement(&((dx_pso*)self)->ref);
    *out = self;
    return S_OK;
}

static ULONG STDMETHODCALLTYPE pso_addref(ID3D12PipelineState* self)
{
    return (ULONG)InterlockedIncrement(&((dx_pso*)self)->ref);
}

/* The VkPipeline stays in the pipeline cache. */
static ULONG STDMETHODCALLTYPE pso_release(ID3D12PipelineState* self)
{
    dx_pso* p = (dx_pso*)self;
    const LONG n = InterlockedDecrement(&p->ref);
    if (!n)
        free(p);
    return (ULONG)n;
}

static dx_pso* dx_pso_new(const dx_layout* l, int compute)
{
    dx_pso* p = (dx_pso*)calloc(1, sizeof *p);
    if (p) {
        p->lpVtbl = &s_pso_vt;
        p->ref = 1;
        p->layout = l;
        p->compute = compute;
    }
    return p;
}

void rsx_vk_dx_depth_bounds_next(int on)
{
    t_depth_bounds = on;
}

HRESULT dx_pso_graphics(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, dx_pso** out)
{
    const int bounds = t_depth_bounds;
    t_depth_bounds = 0;
    *out = NULL;
    const dx_rootsig* rs = (const dx_rootsig*)pd->pRootSignature;
    if (!rs) {
        DX_NOT_DONE("pipelines without a root signature\n");
        return E_NOTIMPL;
    }
    rsx_vk_reflect vr, pr;
    memset(&pr, 0, sizeof pr);
    if (rsx_vk_spirv_reflect(pd->VS.pShaderBytecode, pd->VS.BytecodeLength, &vr) ||
        (pd->PS.BytecodeLength &&
         rsx_vk_spirv_reflect(pd->PS.pShaderBytecode, pd->PS.BytecodeLength, &pr))) {
        DX_LOG("pipeline: a shader is not SPIR-V\n");
        return E_INVALIDARG;
    }
    dx_layout* want = (dx_layout*)calloc(1, sizeof *want);
    if (!want)
        return E_OUTOFMEMORY;
    if (dx_collect(want, rs->desc, &vr, VK_SHADER_STAGE_VERTEX_BIT) ||
        dx_collect(want, rs->desc, &pr, VK_SHADER_STAGE_FRAGMENT_BIT)) {
        free(want);
        return E_FAIL;
    }
    const dx_layout* l = dx_layout_get(want);
    dx_pso* p = l ? dx_pso_new(l, 0) : NULL;
    if (!p)
        return E_FAIL;
    if (rsx_vk_pipeline_graphics_layout(dx.pipes, pd, l->layout, l->id, bounds, &p->vk)) {
        free(p);
        return E_FAIL;
    }
    for (UINT i = 0; vr.n_in && i < pd->InputLayout.NumElements; i++)
        if (pd->InputLayout.pInputElementDescs[i].InputSlot < DX_MAX_VB)
            p->vb_mask |= 1u << pd->InputLayout.pInputElementDescs[i].InputSlot;
    p->n_color = pd->NumRenderTargets > 8u ? 8u : pd->NumRenderTargets;
    for (uint32_t i = 0; i < p->n_color; i++)
        p->has_color[i] = pd->RTVFormats[i] != DXGI_FORMAT_UNKNOWN;
    p->has_depth = pd->DSVFormat != DXGI_FORMAT_UNKNOWN;
    const D3D12_DEPTH_STENCIL_DESC* d = &pd->DepthStencilState;
    p->depth_write = p->has_depth &&
        ((d->DepthEnable && d->DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL) ||
         (d->StencilEnable && d->StencilWriteMask));
    *out = p;
    return S_OK;
}

HRESULT dx_pso_compute(const D3D12_COMPUTE_PIPELINE_STATE_DESC* pd, dx_pso** out)
{
    *out = NULL;
    const dx_rootsig* rs = (const dx_rootsig*)pd->pRootSignature;
    if (!rs) {
        DX_NOT_DONE("compute pipelines without a root signature\n");
        return E_NOTIMPL;
    }
    rsx_vk_reflect cr;
    if (rsx_vk_spirv_reflect(pd->CS.pShaderBytecode, pd->CS.BytecodeLength, &cr)) {
        DX_LOG("pipeline: the compute shader is not SPIR-V\n");
        return E_INVALIDARG;
    }
    dx_layout* want = (dx_layout*)calloc(1, sizeof *want);
    if (!want)
        return E_OUTOFMEMORY;
    if (dx_collect(want, rs->desc, &cr, VK_SHADER_STAGE_COMPUTE_BIT)) {
        free(want);
        return E_FAIL;
    }
    const dx_layout* l = dx_layout_get(want);
    dx_pso* p = l ? dx_pso_new(l, 1) : NULL;
    if (!p)
        return E_FAIL;
    if (rsx_vk_pipeline_compute_layout(dx.pipes, pd->CS.pShaderBytecode, pd->CS.BytecodeLength,
                                       l->layout, l->id, &p->vk)) {
        free(p);
        return E_FAIL;
    }
    *out = p;
    return S_OK;
}

/* ---- descriptor sets ----------------------------------------------------- */

/* The heap descriptor behind an element of a table binding. */
static const dx_desc* dx_element(const dx_binding* b, uint32_t element, const dx_arg* args)
{
    if (b->root || b->param >= DX_MAX_PARAMS || !args[b->param].table)
        return NULL;
    return args[b->param].table + b->table_at + element;
}

const dx_desc* dx_binding_image(const dx_binding* b, uint32_t element, const dx_arg* args)
{
    if (b->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE && b->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
        return NULL;
    const dx_desc* d = dx_element(b, element, args);
    const int kind = b->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ? DX_SRV_TEX : DX_UAV_TEX;
    /* Aliased ranges: a 2D view behind a cube declaration counts as empty. */
    return d && d->kind == kind && d->dim == b->dim && d->view && dx_desc_live(d) ? d : NULL;
}

void dx_set_cache_reset(dx_alloc* a)
{
    a->binds = 0;
    if (!a->set_cache)
        return;
    if (!++a->cache_gen) {
        memset(a->set_cache->slots, 0, sizeof a->set_cache->slots);
        a->cache_gen = 1;
    }
    a->set_cache->arena_used = 0;
}

void dx_set_cache_free(dx_alloc* a)
{
    free(a->set_cache);
    a->set_cache = NULL;
    a->cache_gen = 0;
    a->binds = 0;
}

static int dx_buffer_info(dx_alloc* a, const dx_binding* b, const dx_arg* args,
                          VkDescriptorBufferInfo* out, uint32_t* serial_out, uint32_t* dyn_out)
{
    const VkPhysicalDeviceLimits* lim = &dx.vk->props.limits;
    const int dyn_ubo = b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    const int dyn_ssbo = b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    const int uniform = dyn_ubo || b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    VkDeviceSize most = uniform ? lim->maxUniformBufferRange : lim->maxStorageBufferRange;
    if (dyn_ubo && most > DX_UBO_DYN_CAP)
        most = DX_UBO_DYN_CAP;
    if (dyn_ssbo && most > DX_SSBO_DYN_CAP)
        most = DX_SSBO_DYN_CAP;
    VkDeviceSize align = uniform ? lim->minUniformBufferOffsetAlignment : lim->minStorageBufferOffsetAlignment;
    const dx_res* r = NULL;
    VkDeviceSize off = 0, range = 0;
    *serial_out = 0;
    if (dyn_out)
        *dyn_out = 0;
    if (b->root == 2) {   /* root constants */
        VkDeviceSize ch_off = 0;
        const VkDeviceSize size = (VkDeviceSize)b->table_at * 4u;
        if (dx_alloc_constants(a, args[b->param].constants, size, &out->buffer, &ch_off))
            return -1;
        out->range = size;
        if (dyn_ubo) {
            if (ch_off > UINT32_MAX) {
                DX_NOT_DONE("dynamic root constant offset > 4 GB\n");
                return -1;
            }
            out->offset = 0;
            *dyn_out = (uint32_t)ch_off;
        } else {
            out->offset = ch_off;
        }
        return 0;
    }
    if (b->root) {
        const D3D12_GPU_VIRTUAL_ADDRESS va = args[b->param].va;
        if (va)
            r = dx_res_from_va(va, &off);
        if (r && off < r->buf.size)
            range = r->buf.size - off;
    } else {
        const dx_desc* d = dx_element(b, 0, args);
        if (d && (d->kind == DX_SRV_BUF || d->kind == DX_UAV_BUF) && dx_desc_live(d) &&
            d->offset < d->res->buf.size) {
            r = d->res;
            off = d->offset;
            range = d->range < r->buf.size - off ? d->range : r->buf.size - off;
        }
    }
    if (!range) {   /* empty */
        out->offset = 0;
        if (dx.vk->has_null_descriptor) {
            out->buffer = VK_NULL_HANDLE;
            out->range = VK_WHOLE_SIZE;
        } else {
            out->buffer = dx.bind->dummy_buf.handle;
            out->range = dx.bind->dummy_buf.size < most ? dx.bind->dummy_buf.size : most;
        }
        return 0;
    }
    if (!align)
        align = 1;
    if (off % align) {
        DX_NOT_DONE("a buffer view at offset %llu, the card needs a multiple of %llu\n",
                    (unsigned long long)off, (unsigned long long)align);
        return -1;
    }
    if ((dyn_ubo || dyn_ssbo) && off > UINT32_MAX) {
        DX_NOT_DONE("dynamic buffer offset %llu > 4 GB\n", (unsigned long long)off);
        return -1;
    }
    out->buffer = r->buf.handle;
    out->offset = dyn_ubo || dyn_ssbo ? 0 : off;
    out->range = range < most ? range : most;
    *serial_out = r->serial;
    if (dyn_ubo || dyn_ssbo)
        *dyn_out = (uint32_t)off;
    return 0;
}

static uint64_t dx_key_hash(const uint64_t* key, uint32_t n)
{
    uint64_t h = 14695981039346656037ull;
    for (uint32_t i = 0; i < n; i++) {
        h ^= key[i];
        h *= 1099511628211ull;
    }
    return h ? h : 1ull;
}

int dx_bind_cached(dx_alloc* a, VkCommandBuffer cmd, VkPipelineBindPoint point, const dx_layout* l,
                   const dx_arg* args, dx_bind_state* st, uint32_t changed)
{
    VkDescriptorSet set[DX_MAX_SETS] = {0};
    uint32_t dyn_n[DX_MAX_SETS] = {0};
    uint32_t dyn[DX_MAX_SETS][DX_MAX_DYN_OFF];
    struct { uint64_t hash; uint32_t key_off; uint16_t kw; } pend[DX_MAX_SETS] = {0};
    VkWriteDescriptorSet w[DX_MAX_BINDINGS];
    VkDescriptorImageInfo img[DX_MAX_DESCRIPTORS];
    VkDescriptorBufferInfo buf[DX_MAX_BINDINGS];
    uint32_t n_w = 0, n_img = 0, n_buf = 0;

    a->binds++;
    if (!a->set_cache && a->binds > 8u) {
        a->set_cache = (dx_set_cache*)calloc(1, sizeof *a->set_cache);
        if (a->set_cache)
            a->cache_gen = 1;
    }
    dx_set_cache* cache = a->set_cache;

    for (uint32_t s = 0; s < l->n_sets; s++) {
        if (l->set_start[s] >= l->set_end[s])
            continue;
        if (st && st->l == l && st->set[s] && !(l->params[s] & changed)) {   /* still bound, nothing of it changed */
            a->n_skip++;
            continue;
        }
        uint64_t key[DX_SET_KEY_MAX];
        uint32_t kw = 0;
        int can_cache = cache != NULL;
        key[kw++] = (uint64_t)(uintptr_t)l->sets[s];
        const uint32_t w0 = n_w, img0 = n_img, buf0 = n_buf;

        for (uint32_t i = l->set_start[s]; i < l->set_end[s]; i++) {
            const dx_binding* b = &l->b[i];
            if (b->sampler)
                continue;   /* immutable, part of the layout */
            w[n_w] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding, .descriptorCount = b->count, .descriptorType = b->type };
            if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
                b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC ||
                b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
                if (b->count != 1) {
                    DX_NOT_DONE("arrays of buffers\n");
                    return -1;
                }
                uint32_t serial = 0, d_off = 0;
                const int is_dyn = b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
                                   b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
                if (dx_buffer_info(a, b, args, &buf[n_buf], &serial, is_dyn ? &d_off : NULL))
                    return -1;
                if (is_dyn) {
                    dyn[s][dyn_n[s]++] = d_off;
                    if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC && d_off && buf[n_buf].range < DX_SSBO_DYN_CAP)
                        can_cache = 0;   /* the end of the ring: a range of its own, not found again */
                    if (kw + 2u <= DX_SET_KEY_MAX) {
                        key[kw++] = (uint64_t)(uintptr_t)buf[n_buf].buffer;
                        key[kw++] = ((uint64_t)serial << 32) |
                                    (buf[n_buf].range == VK_WHOLE_SIZE ? 0xFFFFFFFFu : (uint32_t)buf[n_buf].range);
                    } else
                        can_cache = 0;
                } else {
                    if (b->root) {
                        can_cache = 0;   /* a new address for every draw: never found again */
                    } else if (kw + 4u <= DX_SET_KEY_MAX) {
                        key[kw++] = (uint64_t)(uintptr_t)buf[n_buf].buffer;
                        key[kw++] = buf[n_buf].offset;
                        key[kw++] = buf[n_buf].range;
                        key[kw++] = serial;
                    } else
                        can_cache = 0;
                }
                w[n_w++].pBufferInfo = &buf[n_buf++];
                continue;
            }
            w[n_w++].pImageInfo = &img[n_img];
            for (uint32_t e = 0; e < b->count; e++) {
                VkDescriptorImageInfo* ii = &img[n_img++];
                memset(ii, 0, sizeof *ii);
                if (b->type == VK_DESCRIPTOR_TYPE_SAMPLER) {
                    const dx_desc* d = dx_element(b, e, args);
                    ii->sampler = d && d->kind == DX_SMP && d->sampler ? d->sampler : dx.bind->default_sampler;
                    if (kw + 1u <= DX_SET_KEY_MAX)
                        key[kw++] = (uint64_t)(uintptr_t)ii->sampler;
                    else
                        can_cache = 0;
                    continue;
                }
                const dx_desc* d = dx_binding_image(b, e, args);
                if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                    ii->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                else if (!d)
                    ii->imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                else if (d->res->keep_general)
                    ii->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                else if (d->res->img.format.aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
                    ii->imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                else
                    ii->imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                if (d) {
                    ii->imageView = d->view;
                } else if (!dx.vk->has_null_descriptor) {
                    if (b->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) {
                        DX_NOT_DONE("an empty storage image on a card without null descriptors\n");
                        return -1;
                    }
                    ii->imageView = rsx_vk_bind_dummy_view(dx.bind, (rsx_vk_tex_dim)b->dim);
                }
                if (kw + 2u <= DX_SET_KEY_MAX) {
                    key[kw++] = (uint64_t)(uintptr_t)ii->imageView;
                    key[kw++] = ((uint64_t)(d ? d->serial : 0u) << 32) | (uint32_t)ii->imageLayout;
                } else
                    can_cache = 0;
            }
        }

        uint64_t h = 0;
        if (can_cache) {
            h = dx_key_hash(key, kw);
            for (uint32_t p = 0; p < 8u; p++) {
                dx_set_slot* sl = &cache->slots[(uint32_t)(h + p) & (DX_SET_CACHE_SLOTS - 1u)];
                if (sl->gen != a->cache_gen)
                    break;
                if (sl->hash == h && sl->key_words == kw &&
                    !memcmp(&cache->arena[sl->key_off], key, (size_t)kw * sizeof *key)) {
                    set[s] = sl->set;
                    a->n_hit++;
                    n_w = w0; n_img = img0; n_buf = buf0;
                    break;
                }
            }
        }
        if (!set[s]) {
            a->n_miss++;
            if (dx_alloc_set(a, l->sets[s], &set[s]))
                return -1;
            for (uint32_t k = w0; k < n_w; k++)
                w[k].dstSet = set[s];
            if (can_cache && cache->arena_used + kw <= DX_SET_CACHE_ARENA) {
                memcpy(&cache->arena[cache->arena_used], key, (size_t)kw * sizeof *key);
                pend[s].hash = h;
                pend[s].key_off = cache->arena_used;
                pend[s].kw = (uint16_t)kw;
                cache->arena_used += kw;
            }
        }
    }

    if (n_w)
        dx.vk->fn.vkUpdateDescriptorSets(dx.vk->device, n_w, w, 0, NULL);
    /* Publish newly populated sets into the cache only after vkUpdateDescriptorSets completes. */
    for (uint32_t s = 0; cache && s < l->n_sets; s++) {
        if (!pend[s].kw)
            continue;
        dx_set_slot* ins = &cache->slots[(uint32_t)pend[s].hash & (DX_SET_CACHE_SLOTS - 1u)];
        for (uint32_t p = 0; p < 8u; p++) {
            dx_set_slot* sl = &cache->slots[(uint32_t)(pend[s].hash + p) & (DX_SET_CACHE_SLOTS - 1u)];
            if (sl->gen != a->cache_gen) { ins = sl; break; }
        }
        ins->hash = pend[s].hash;
        ins->set = set[s];
        ins->gen = a->cache_gen;
        ins->key_off = pend[s].key_off;
        ins->key_words = pend[s].kw;
    }

    /* Guard #8b (Vulkan §14.2.2): pipeline layout incompatibility at first_diff disturbs
     * sets [first_diff..3]; skip vkCmdBindDescriptorSets when (set, dyn[]) is unchanged. */
    if (st) {
        uint32_t first_diff = DX_MAX_SETS;
        for (uint32_t s = 0; s < DX_MAX_SETS; s++) {
            const VkDescriptorSetLayout want = s < l->n_sets ? l->sets[s] : VK_NULL_HANDLE;
            if (want != st->dsl[s]) { first_diff = s; break; }
        }
        st->l = l;
        for (uint32_t s = first_diff; s < DX_MAX_SETS; s++) {
            st->dsl[s] = s < l->n_sets ? l->sets[s] : VK_NULL_HANDLE;
            st->set[s] = VK_NULL_HANDLE;
            st->dyn_n[s] = 0;
        }
    }
    for (uint32_t s = 0; s < l->n_sets; s++) {
        if (!set[s])
            continue;
        if (st && st->set[s] == set[s] && st->dyn_n[s] == dyn_n[s] &&
            (!dyn_n[s] || !memcmp(st->dyn[s], dyn[s], dyn_n[s] * sizeof(uint32_t)))) {
            a->n_skip++;
            continue;
        }
        dx.vk->fn.vkCmdBindDescriptorSets(cmd, point, l->layout, s, 1, &set[s],
                                          dyn_n[s], dyn_n[s] ? dyn[s] : NULL);
        a->n_bind++;
        if (st) {
            st->set[s] = set[s];
            st->dyn_n[s] = dyn_n[s];
            if (dyn_n[s])
                memcpy(st->dyn[s], dyn[s], dyn_n[s] * sizeof(uint32_t));
        }
    }
    return 0;
}

int dx_bind(dx_alloc* a, VkCommandBuffer cmd, VkPipelineBindPoint point, const dx_layout* l,
            const dx_arg* args)
{
    return dx_bind_cached(a, cmd, point, l, args, NULL, ~0u);
}

/* ---- device methods ------------------------------------------------------ */
static HRESULT STDMETHODCALLTYPE dev_rootsig(ID3D12Device* self, UINT node, const void* blob, SIZE_T size,
                                             REFIID riid, void** out)
{
    (void)self; (void)node; (void)riid;
    return dx_rootsig_create(blob, size, (dx_rootsig**)out);
}

static HRESULT STDMETHODCALLTYPE dev_graphics(ID3D12Device* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd,
                                              REFIID riid, void** out)
{
    (void)self; (void)riid;
    return dx_pso_graphics(pd, (dx_pso**)out);
}

static HRESULT STDMETHODCALLTYPE dev_compute(ID3D12Device* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* pd,
                                             REFIID riid, void** out)
{
    (void)self; (void)riid;
    return dx_pso_compute(pd, (dx_pso**)out);
}

void dx_shader_device(ID3D12DeviceVtbl* d)
{
    d->CreateRootSignature = dev_rootsig;
    d->CreateGraphicsPipelineState = dev_graphics;
    d->CreateComputePipelineState = dev_compute;

    ID3D12RootSignatureVtbl* r = &s_root_vt;
    memset(r, 0, sizeof *r);
    r->QueryInterface = root_query;
    r->AddRef = root_addref;
    r->Release = root_release;
    dx_fill_missing(r, sizeof *r, "ID3D12RootSignature");

    ID3D12PipelineStateVtbl* p = &s_pso_vt;
    memset(p, 0, sizeof *p);
    p->QueryInterface = pso_query;
    p->AddRef = pso_addref;
    p->Release = pso_release;
    dx_fill_missing(p, sizeof *p, "ID3D12PipelineState");
}
