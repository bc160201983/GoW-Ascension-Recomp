/*
 * ps3recomp - Vulkan stand-ins for DirectX 12: buffers, textures, views and
 * samplers. See rsx_vk_dx_int.h.
 *
 * A released resource is destroyed only when the next submit is done. Its
 * struct and GPU address slot are then used again.
 */
#include "rsx_vk_dx_int.h"

#define DX_MAX_RES 65536u

static SRWLOCK       s_lock;                /* guards everything below and the view lists */
static dx_res*       s_slots[DX_MAX_RES];
static uint32_t      s_slot_count;
static dx_res*       s_free;
static dx_res*       s_new;                 /* needs its first layout or zeroing */
static dx_res*       s_retired;
static volatile LONG s_has_new, s_has_retired;
static dx_res**      s_uploads;             /* active mapped non-readback buffers */
static uint32_t      s_upload_count, s_upload_cap;
static volatile LONG s_noncoherent_uploads;
static uint32_t      s_serial;
static ID3D12ResourceVtbl s_res_vt;

/* ---- methods ------------------------------------------------------------- */
static HRESULT STDMETHODCALLTYPE res_query(ID3D12Resource* self, REFIID riid, void** out)
{
    if (!out)
        return E_POINTER;
    if (!IsEqualGUID(riid, &IID_IUnknown) && !IsEqualGUID(riid, &IID_ID3D12Resource)) {
        *out = NULL;
        return E_NOINTERFACE;
    }
    InterlockedIncrement(&((dx_res*)self)->ref);
    *out = self;
    return S_OK;
}

static ULONG STDMETHODCALLTYPE res_addref(ID3D12Resource* self)
{
    return (ULONG)InterlockedIncrement(&((dx_res*)self)->ref);
}

static void res_drop_private(dx_private* p)
{
    while (p) {
        dx_private* next = p->next;
        if (p->object)
            p->object->lpVtbl->Release(p->object);
        free(p);
        p = next;
    }
}

static void res_unlink(dx_res** head, const dx_res* r)
{
    for (dx_res** p = head; *p; p = &(*p)->next)
        if (*p == r) {
            *p = r->next;
            return;
        }
}

static ULONG STDMETHODCALLTYPE res_release(ID3D12Resource* self)
{
    dx_res* r = (dx_res*)self;
    const LONG n = InterlockedDecrement(&r->ref);
    if (n)
        return (ULONG)n;
    AcquireSRWLockExclusive(&s_lock);
    dx_private* priv = r->priv;
    r->priv = NULL;
    r->serial = 0;
    if (r->upload_idx >= 0) {
        const uint32_t idx = (uint32_t)r->upload_idx;
        dx_res* last = s_uploads[--s_upload_count];
        s_uploads[idx] = last;
        last->upload_idx = (int32_t)idx;
        r->upload_idx = -1;
        if (!r->buf.coherent)
            InterlockedDecrement(&s_noncoherent_uploads);
    }
    if (r->pending_init) {
        res_unlink(&s_new, r);
        s_has_new = s_new != NULL;
    }
    r->pending_init = 0;
    r->retire_at = (uint64_t)dx.submitted + 1u;
    r->next = s_retired;
    s_retired = r;
    s_has_retired = 1;
    ReleaseSRWLockExclusive(&s_lock);
    res_drop_private(priv);   /* outside: it may come back into this file */
    return 0;
}

static HRESULT STDMETHODCALLTYPE res_map(ID3D12Resource* self, UINT sub, const D3D12_RANGE* range, void** data)
{
    dx_res* r = (dx_res*)self;
    (void)sub; (void)range;
    if (!r->is_buffer || !r->buf.mapped) {
        DX_NOT_DONE("Map of a resource that is not an upload or readback buffer\n");
        return E_FAIL;
    }
    if (r->heap == D3D12_HEAP_TYPE_READBACK && rsx_vk_buffer_invalidate(dx.mem, &r->buf, 0, r->buf.size))
        return E_FAIL;
    if (data)
        *data = r->buf.mapped;
    return S_OK;
}

static void STDMETHODCALLTYPE res_unmap(ID3D12Resource* self, UINT sub, const D3D12_RANGE* written)
{
    dx_res* r = (dx_res*)self;
    (void)sub; (void)written;
    if (r->is_buffer && r->buf.mapped && r->heap != D3D12_HEAP_TYPE_READBACK)
        rsx_vk_buffer_flush(dx.mem, &r->buf, 0, r->buf.size);
}

static D3D12_RESOURCE_DESC* STDMETHODCALLTYPE res_desc(ID3D12Resource* self, D3D12_RESOURCE_DESC* ret)
{
    *ret = ((dx_res*)self)->desc;
    return ret;
}

static D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE res_va(ID3D12Resource* self)
{
    const dx_res* r = (const dx_res*)self;
    return r->is_buffer ? (D3D12_GPU_VIRTUAL_ADDRESS)(r->slot + 1u) << 40 : 0;
}

static HRESULT STDMETHODCALLTYPE res_set_name(ID3D12Resource* self, LPCWSTR name)
{
    (void)self; (void)name;   /* debug names are not used */
    return S_OK;
}

/* s_lock is held. Takes the entry of guid off the list. */
static dx_private* res_take_private(dx_res* r, REFGUID guid)
{
    for (dx_private** p = &r->priv; *p; p = &(*p)->next)
        if (IsEqualGUID(&(*p)->guid, guid)) {
            dx_private* found = *p;
            *p = found->next;
            found->next = NULL;
            return found;
        }
    return NULL;
}

static HRESULT res_put_private(dx_res* r, REFGUID guid, UINT size, const void* data, const IUnknown* object)
{
    dx_private* add = NULL;
    if (size > sizeof add->data) {
        DX_NOT_DONE("private data of %u bytes\n", size);
        return E_NOTIMPL;
    }
    if ((size && data) || object) {
        add = (dx_private*)calloc(1, sizeof *add);
        if (!add)
            return E_OUTOFMEMORY;
        add->guid = *guid;
        if (object) {
            add->object = (IUnknown*)object;
            add->object->lpVtbl->AddRef(add->object);
            add->size = (UINT)sizeof(IUnknown*);
        } else {
            add->size = size;
            memcpy(add->data, data, size);
        }
    }
    AcquireSRWLockExclusive(&s_lock);
    dx_private* old = res_take_private(r, guid);
    if (add) {
        add->next = r->priv;
        r->priv = add;
    }
    ReleaseSRWLockExclusive(&s_lock);
    res_drop_private(old);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE res_set_private(ID3D12Resource* self, REFGUID guid, UINT size, const void* data)
{
    return res_put_private((dx_res*)self, guid, size, data, NULL);
}
static HRESULT STDMETHODCALLTYPE res_set_private_object(ID3D12Resource* self, REFGUID guid, const IUnknown* object)
{
    return res_put_private((dx_res*)self, guid, 0, NULL, object);
}
static HRESULT STDMETHODCALLTYPE res_get_private(ID3D12Resource* self, REFGUID guid, UINT* size, void* data)
{
    HRESULT hr = DXGI_ERROR_NOT_FOUND;
    AcquireSRWLockExclusive(&s_lock);
    for (const dx_private* p = ((dx_res*)self)->priv; p; p = p->next) {
        if (!IsEqualGUID(&p->guid, guid))
            continue;
        if (data && *size >= p->size) {
            if (p->object) {
                p->object->lpVtbl->AddRef(p->object);
                memcpy(data, &p->object, sizeof p->object);
            } else {
                memcpy(data, p->data, p->size);
            }
            hr = S_OK;
        } else {
            hr = data ? DXGI_ERROR_MORE_DATA : S_OK;
        }
        *size = p->size;
        break;
    }
    ReleaseSRWLockExclusive(&s_lock);
    return hr;
}

/* s_lock is held. */
static void res_make_vtable(void)
{
    ID3D12ResourceVtbl* v = &s_res_vt;
    v->QueryInterface = res_query;
    v->AddRef = res_addref;
    v->Release = res_release;
    v->GetPrivateData = res_get_private;
    v->SetPrivateData = res_set_private;
    v->SetPrivateDataInterface = res_set_private_object;
    v->SetName = res_set_name;
    v->Map = res_map;
    v->Unmap = res_unmap;
    v->GetDesc = (void*)res_desc;
    v->GetGPUVirtualAddress = res_va;
    dx_fill_missing(v, sizeof *v, "ID3D12Resource");
}

/* ---- creation and destruction -------------------------------------------- */

/* The graphics card is done with r, or never saw it. */
static void res_destroy(dx_res* r)
{
    while (r->views) {
        dx_view* v = r->views;
        r->views = v->next;
        rsx_vk_view_free(dx.vk, &v->view);
        free(v);
    }
    rsx_vk_buffer_free(dx.mem, &r->buf);
    rsx_vk_image_free(dx.mem, &r->img);
}

/* A resource type that names no format. *open: views may use another format. */
static DXGI_FORMAT res_format(DXGI_FORMAT f, int depth, int* open)
{
    *open = 1;
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:       return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:       return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R8G8_TYPELESS:         return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8_TYPELESS:           return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R32_TYPELESS:          return depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:          return depth ? DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_BC1_TYPELESS:          return DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_TYPELESS:          return DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS:          return DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC4_TYPELESS:          return DXGI_FORMAT_BC4_UNORM;
    case DXGI_FORMAT_BC5_TYPELESS:          return DXGI_FORMAT_BC5_UNORM;
    case DXGI_FORMAT_BC7_TYPELESS:          return DXGI_FORMAT_BC7_UNORM;
    default:
        *open = 0;
        return f;
    }
}

static int res_make_buffer(dx_res* r, const D3D12_HEAP_PROPERTIES* hp)
{
    const VkBufferUsageFlags usage =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    rsx_vk_mem_use use = RSX_VK_MEM_DEVICE;
    if (hp->Type == D3D12_HEAP_TYPE_UPLOAD ||
        (hp->Type == D3D12_HEAP_TYPE_CUSTOM && hp->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE))
        use = RSX_VK_MEM_UPLOAD;
    else if (hp->Type == D3D12_HEAP_TYPE_READBACK ||
             (hp->Type == D3D12_HEAP_TYPE_CUSTOM && hp->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK))
        use = RSX_VK_MEM_READBACK;
    r->is_buffer = 1;
    if (rsx_vk_buffer_make(dx.mem, r->desc.Width, usage, use, &r->buf))
        return -1;
    if (r->buf.mapped) {
        memset(r->buf.mapped, 0, (size_t)r->buf.size);
        return rsx_vk_buffer_flush(dx.mem, &r->buf, 0, r->buf.size);
    }
    r->zero_first = 1;
    return 0;
}

static int res_make_image(dx_res* r)
{
    D3D12_RESOURCE_DESC* rd = &r->desc;
    const int depth = (rd->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    int open = 0;
    rsx_vk_image_desc d = {
        .format = res_format(rd->Format, depth, &open),
        .type = VK_IMAGE_TYPE_2D,
        .width = (uint32_t)rd->Width,
        .height = rd->Height,
        .depth = 1,
        .mips = rd->MipLevels,
        .layers = rd->DepthOrArraySize,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT,
    };
    if (rd->SampleDesc.Count > 1) {
        DX_NOT_DONE("multisampled textures\n");
        return -1;
    }
    if (rd->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        d.type = VK_IMAGE_TYPE_3D;
        d.depth = rd->DepthOrArraySize;
        d.layers = 1;
    } else if (rd->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        d.type = VK_IMAGE_TYPE_1D;
    } else if (d.layers >= 6 && d.width == d.height) {
        d.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }
    if (!d.mips) {   /* 0: a full chain */
        uint32_t largest = d.width > d.height ? d.width : d.height;
        if (d.depth > largest)
            largest = d.depth;
        for (d.mips = 1; largest > 1; largest >>= 1)
            d.mips++;
        rd->MipLevels = (UINT16)d.mips;
    }
    if (open)
        d.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (rd->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
        d.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (depth)
        d.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (rd->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
        d.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    r->zero_first = (rd->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                  D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0;
    return rsx_vk_image_make(dx.mem, &d, &r->img);
}

VkImageLayout dx_state_layout(D3D12_RESOURCE_STATES s, const dx_res* r)
{
    if (!r || r->keep_general)
        return VK_IMAGE_LAYOUT_GENERAL;
    if (s == D3D12_RESOURCE_STATE_COMMON)   /* == D3D12_RESOURCE_STATE_PRESENT == 0 */
        return r->is_swap ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    if (s & D3D12_RESOURCE_STATE_RENDER_TARGET)
        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    if (s & D3D12_RESOURCE_STATE_DEPTH_WRITE)
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    if (s & D3D12_RESOURCE_STATE_COPY_DEST)
        return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    if (s == D3D12_RESOURCE_STATE_COPY_SOURCE)
        return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (s & D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        return VK_IMAGE_LAYOUT_GENERAL;
    const D3D12_RESOURCE_STATES readonly =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_DEPTH_READ |
        D3D12_RESOURCE_STATE_GENERIC_READ;
    if ((s & ~readonly) == 0)
        return (r->img.format.aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
            ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return VK_IMAGE_LAYOUT_GENERAL;
}

/* Narrow Vulkan stage/access masks for a DirectX 12 resource state.
 * wr: write accesses (for srcAccessMask); rw: read/write accesses (for dstAccessMask). */
void dx_state_sync(D3D12_RESOURCE_STATES s, int is_swap,
                   VkPipelineStageFlags2* st, VkAccessFlags2* wr, VkAccessFlags2* rw)
{
    static const struct {
        D3D12_RESOURCE_STATES bit;
        VkPipelineStageFlags2 stage;
        VkAccessFlags2        w, a;
    } map[] = {
        { D3D12_RESOURCE_STATE_RENDER_TARGET, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
          VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT },
        { D3D12_RESOURCE_STATE_DEPTH_WRITE,
          VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
          VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
          VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT },
        { D3D12_RESOURCE_STATE_DEPTH_READ,
          VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
          0, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT },
        { D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
          0, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT },
        { D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
          VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
          0, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT },
        { D3D12_RESOURCE_STATE_COPY_SOURCE, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
          0, VK_ACCESS_2_TRANSFER_READ_BIT },
        { D3D12_RESOURCE_STATE_COPY_DEST, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
          VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT },
        { D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
          VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
          VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT },
        { D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
          VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
          0, VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_UNIFORM_READ_BIT },
        { D3D12_RESOURCE_STATE_INDEX_BUFFER, VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT,
          0, VK_ACCESS_2_INDEX_READ_BIT },
    };
    if (s == D3D12_RESOURCE_STATE_COMMON) {   /* == D3D12_RESOURCE_STATE_PRESENT == 0; Guard #3 */
        *st = is_swap ? VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        *wr = is_swap ? 0 : VK_ACCESS_2_MEMORY_WRITE_BIT;
        *rw = is_swap ? VK_ACCESS_2_TRANSFER_READ_BIT
                      : (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
        return;
    }
    VkPipelineStageFlags2 stage = 0;
    VkAccessFlags2 w = 0, a = 0;
    D3D12_RESOURCE_STATES known = 0;
    for (uint32_t i = 0; i < (uint32_t)(sizeof map / sizeof map[0]); i++)
        if (s & map[i].bit) { stage |= map[i].stage; w |= map[i].w; a |= map[i].a; known |= map[i].bit; }
    if ((s & ~known) || !stage) {
        stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        w = VK_ACCESS_2_MEMORY_WRITE_BIT;
        a = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    }
    *st = stage; *wr = w; *rw = a;
}

HRESULT dx_res_create(const D3D12_HEAP_PROPERTIES* hp, const D3D12_RESOURCE_DESC* rd,
                      D3D12_RESOURCE_STATES state, dx_res** out)
{
    *out = NULL;
    AcquireSRWLockExclusive(&s_lock);
    if (!s_res_vt.Release)
        res_make_vtable();
    dx_res* r = s_free;
    if (r) {
        s_free = r->next;
    } else if (s_slot_count < DX_MAX_RES) {
        r = (dx_res*)calloc(1, sizeof *r);
        if (r) {
            r->slot = s_slot_count;
            s_slots[s_slot_count++] = r;
        }
    }
    ReleaseSRWLockExclusive(&s_lock);
    if (!r) {
        DX_LOG("no room for another resource\n");
        return E_OUTOFMEMORY;
    }
    const uint32_t slot = r->slot;
    memset(r, 0, sizeof *r);
    r->slot = slot;
    r->upload_idx = -1;
    r->lpVtbl = &s_res_vt;
    r->ref = 1;
    r->desc = *rd;
    r->heap = hp->Type;
    const int failed = rd->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? res_make_buffer(r, hp)
                                                                       : res_make_image(r);
    if (failed) {
        res_destroy(r);
    } else if (r->is_buffer) {
        r->init_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    } else {
        r->keep_general = state == D3D12_RESOURCE_STATE_COMMON ? 1u : 0u;
        r->init_layout = dx_state_layout(state, r);
    }
    int oom_upload = 0;
    AcquireSRWLockExclusive(&s_lock);
    if (!failed && r->is_buffer && r->buf.mapped && r->heap != D3D12_HEAP_TYPE_READBACK) {
        if (s_upload_count == s_upload_cap) {
            const uint32_t cap = s_upload_cap ? s_upload_cap * 2u : 32u;
            dx_res** more = (dx_res**)realloc(s_uploads, cap * sizeof *more);
            if (more) {
                s_uploads = more;
                s_upload_cap = cap;
            } else {
                oom_upload = 1;
            }
        }
        if (!oom_upload) {
            r->upload_idx = (int32_t)s_upload_count;
            s_uploads[s_upload_count++] = r;
            if (!r->buf.coherent)
                InterlockedIncrement(&s_noncoherent_uploads);
        }
    }
    if (failed || oom_upload) {
        if (oom_upload)
            res_destroy(r);
        r->next = s_free;
        s_free = r;
    } else {
        if (!++s_serial)
            s_serial = 1;
        r->serial = s_serial;
        if (!r->is_buffer || r->zero_first) {
            r->pending_init = 1;
            r->next = s_new;
            s_new = r;
            s_has_new = 1;
        }
    }
    ReleaseSRWLockExclusive(&s_lock);
    if (failed || oom_upload)
        return oom_upload ? E_OUTOFMEMORY : E_FAIL;
    *out = r;
    return S_OK;
}

dx_res* dx_res_from_va(D3D12_GPU_VIRTUAL_ADDRESS va, VkDeviceSize* offset)
{
    const uint64_t slot = va >> 40;
    *offset = va & ((1ull << 40) - 1u);
    if (!slot || slot > DX_MAX_RES)
        return NULL;
    dx_res* r = s_slots[slot - 1u];
    return r && r->serial && r->is_buffer ? r : NULL;
}

void dx_res_collect(uint64_t completed)
{
    if (!s_has_retired)
        return;
    AcquireSRWLockExclusive(&s_lock);
    for (dx_res** p = &s_retired; *p;) {
        dx_res* r = *p;
        if (r->retire_at > completed) {
            p = &r->next;
            continue;
        }
        *p = r->next;
        res_destroy(r);
        r->next = s_free;
        s_free = r;
    }
    s_has_retired = s_retired != NULL;
    ReleaseSRWLockExclusive(&s_lock);
}

int dx_res_has_new(void)
{
    return s_has_new != 0;
}

static void res_memory_barrier(VkCommandBuffer cmd)
{
    VkMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
    };
    VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &b,
    };
    dx.vk->fn.vkCmdPipelineBarrier2(cmd, &dep);
}

void dx_res_record_new(VkCommandBuffer cmd)
{
    AcquireSRWLockExclusive(&s_lock);
    for (dx_res* r = s_new; r; r = r->next) {
        r->pending_init = 0;
        if (r->is_buffer) {
            dx.vk->fn.vkCmdFillBuffer(cmd, r->buf.handle, 0, VK_WHOLE_SIZE, 0);
            continue;
        }
        const VkImageSubresourceRange all = {
            r->img.format.aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
        const VkImageLayout target = r->init_layout;
        const VkImageLayout first = r->zero_first ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : target;
        VkImageMemoryBarrier2 b = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_NONE,
            .dstStageMask = r->zero_first ? VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT
                                          : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .dstAccessMask = r->zero_first ? VK_ACCESS_2_TRANSFER_WRITE_BIT
                                           : (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT),
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = first,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = r->img.handle,
            .subresourceRange = all,
        };
        VkDependencyInfo dep = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = 1,
            .pImageMemoryBarriers = &b,
        };
        dx.vk->fn.vkCmdPipelineBarrier2(cmd, &dep);
        if (!r->zero_first)
            continue;
        if (r->img.format.aspects == VK_IMAGE_ASPECT_COLOR_BIT) {
            const VkClearColorValue zero = {0};
            dx.vk->fn.vkCmdClearColorImage(cmd, r->img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                           &zero, 1, &all);
        } else {
            const VkClearDepthStencilValue zero = {0};
            dx.vk->fn.vkCmdClearDepthStencilImage(cmd, r->img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                  &zero, 1, &all);
        }
        if (target != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = target;
            dx.vk->fn.vkCmdPipelineBarrier2(cmd, &dep);
        }
    }
    s_new = NULL;
    s_has_new = 0;
    res_memory_barrier(cmd);
    ReleaseSRWLockExclusive(&s_lock);
}

void dx_res_flush_uploads(void)
{
    if (!s_noncoherent_uploads && !dx.vk->validation)
        return;
    AcquireSRWLockShared(&s_lock);
    for (uint32_t i = 0; i < s_upload_count; i++)
        rsx_vk_buffer_flush(dx.mem, &s_uploads[i]->buf, 0, s_uploads[i]->buf.size);
    ReleaseSRWLockShared(&s_lock);
}

void dx_res_shutdown(void)
{
    for (uint32_t i = 0; i < s_slot_count; i++) {
        dx_res* r = s_slots[i];
        res_drop_private(r->priv);
        res_destroy(r);
        free(r);
        s_slots[i] = NULL;
    }
    free(s_uploads);
    s_uploads = NULL;
    s_upload_count = s_upload_cap = 0;
    s_noncoherent_uploads = 0;
    s_slot_count = 0;
    s_free = s_new = s_retired = NULL;
    s_has_new = s_has_retired = 0;
}

/* ---- views --------------------------------------------------------------- */
static VkImageView res_view(dx_res* r, const rsx_vk_view_desc* d)
{
    VkImageView found = VK_NULL_HANDLE;
    AcquireSRWLockExclusive(&s_lock);
    for (const dx_view* v = r->views; v && !found; v = v->next)
        if (!memcmp(&v->key, d, sizeof *d))
            found = v->view;
    if (!found) {
        dx_view* v = (dx_view*)calloc(1, sizeof *v);
        if (v && !rsx_vk_view_make(dx.mem, &r->img, d, &v->view)) {
            v->key = *d;
            v->next = r->views;
            r->views = v;
            found = v->view;
        } else {
            free(v);
        }
    }
    ReleaseSRWLockExclusive(&s_lock);
    return found;
}

/* The format a view of r is made with, UNKNOWN: the image's own. A depth image
 * can only be seen with its own format. */
static DXGI_FORMAT res_view_format(const dx_res* r, DXGI_FORMAT f)
{
    if (f == DXGI_FORMAT_UNKNOWN || f == r->desc.Format)
        return DXGI_FORMAT_UNKNOWN;
    if (r->img.format.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) {
        rsx_vk_format v;
        if (rsx_vk_format_find(f, dx.mem->depth24, &v) || v.format != r->img.format.format)
            return DXGI_FORMAT_UNKNOWN;
    }
    return f;
}

static void res_desc_target(dx_desc* out, dx_res* r, uint8_t kind)
{
    memset(out, 0, sizeof *out);
    out->kind = kind;
    out->res = r;
    out->serial = r ? r->serial : 0;
}

static void res_desc_buffer(dx_desc* out, uint64_t first, uint32_t count, uint32_t stride, int raw,
                            DXGI_FORMAT format)
{
    uint32_t each = stride;
    if (!each) {
        rsx_vk_format f;
        if (raw)
            each = 4;
        else if (!rsx_vk_format_find(format, dx.mem->depth24, &f)) {
            DX_NOT_DONE("typed buffer views (format %d)\n", (int)format);
            each = f.block_bytes;
        } else {
            DX_NOT_DONE("typed buffer views of unknown format %d: the view is empty\n", (int)format);
        }
    }
    out->offset = first * each;
    out->range = (VkDeviceSize)count * each;
}

void dx_view_srv(ID3D12Resource* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* d, dx_desc* out)
{
    dx_res* r = (dx_res*)res;
    const int buffer = r ? r->is_buffer : d && d->ViewDimension == D3D12_SRV_DIMENSION_BUFFER;
    res_desc_target(out, r, buffer ? DX_SRV_BUF : DX_SRV_TEX);
    if (d && d->ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE)
        out->dim = RSX_VK_DIM_CUBE;
    else if (d && d->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D)
        out->dim = RSX_VK_DIM_3D;
    if (!r)
        return;   /* a null descriptor */
    if (buffer) {
        if (d)
            res_desc_buffer(out, d->Buffer.FirstElement, d->Buffer.NumElements, d->Buffer.StructureByteStride,
                            (d->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0, d->Format);
        else
            out->range = r->buf.size;
        return;
    }
    rsx_vk_view_desc v;
    memset(&v, 0, sizeof v);
    v.use = RSX_VK_VIEW_SAMPLED;
    v.type = VK_IMAGE_VIEW_TYPE_2D;
    v.layer_count = 1;
    v.has_shader4 = 1;
    v.shader4 = d ? d->Shader4ComponentMapping : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (!d) {
        if (r->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            v.type = VK_IMAGE_VIEW_TYPE_3D;
            out->dim = RSX_VK_DIM_3D;
        }
    } else {
        v.format = res_view_format(r, d->Format);
        UINT mips = 1;
        switch (d->ViewDimension) {
        case D3D12_SRV_DIMENSION_TEXTURE2D:
            v.base_mip = d->Texture2D.MostDetailedMip;
            mips = d->Texture2D.MipLevels;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
            v.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            v.base_mip = d->Texture2DArray.MostDetailedMip;
            mips = d->Texture2DArray.MipLevels;
            v.base_layer = d->Texture2DArray.FirstArraySlice;
            v.layer_count = d->Texture2DArray.ArraySize;
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE:
            v.type = VK_IMAGE_VIEW_TYPE_CUBE;
            v.base_mip = d->TextureCube.MostDetailedMip;
            mips = d->TextureCube.MipLevels;
            v.layer_count = 6;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE3D:
            v.type = VK_IMAGE_VIEW_TYPE_3D;
            v.base_mip = d->Texture3D.MostDetailedMip;
            mips = d->Texture3D.MipLevels;
            break;
        default:
            DX_NOT_DONE("shader views of dimension %d\n", (int)d->ViewDimension);
            return;
        }
        v.mip_count = mips == (UINT)-1 ? 0 : mips;
    }
    out->view = res_view(r, &v);
}

void dx_view_uav(ID3D12Resource* res, const D3D12_UNORDERED_ACCESS_VIEW_DESC* d, dx_desc* out)
{
    dx_res* r = (dx_res*)res;
    const int buffer = r ? r->is_buffer : d && d->ViewDimension == D3D12_UAV_DIMENSION_BUFFER;
    res_desc_target(out, r, buffer ? DX_UAV_BUF : DX_UAV_TEX);
    if (d && d->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D)
        out->dim = RSX_VK_DIM_3D;
    if (!r)
        return;
    if (buffer) {
        if (d)
            res_desc_buffer(out, d->Buffer.FirstElement, d->Buffer.NumElements, d->Buffer.StructureByteStride,
                            (d->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0, d->Format);
        else
            out->range = r->buf.size;
        return;
    }
    rsx_vk_view_desc v;
    memset(&v, 0, sizeof v);
    v.use = RSX_VK_VIEW_STORAGE;
    v.type = out->dim == RSX_VK_DIM_3D ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    v.mip_count = 1;
    v.layer_count = 1;
    if (d) {
        v.format = res_view_format(r, d->Format);
        if (d->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D)
            v.base_mip = d->Texture2D.MipSlice;
        else if (d->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D)
            v.base_mip = d->Texture3D.MipSlice;
        else {
            DX_NOT_DONE("storage views of dimension %d\n", (int)d->ViewDimension);
            return;
        }
    }
    out->view = res_view(r, &v);
}

static void res_view_target(dx_res* r, rsx_vk_view_use use, DXGI_FORMAT format, uint32_t mip,
                            uint32_t layer, dx_desc* out)
{
    rsx_vk_view_desc v;
    if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        DX_NOT_DONE("drawing into 1D or 3D textures\n");
        return;
    }
    memset(&v, 0, sizeof v);
    v.format = format;
    v.use = use;
    v.type = VK_IMAGE_VIEW_TYPE_2D;
    v.base_mip = mip;
    v.mip_count = 1;
    v.base_layer = layer;
    v.layer_count = 1;
    out->view = res_view(r, &v);
    out->width = r->img.width >> mip ? r->img.width >> mip : 1;
    out->height = r->img.height >> mip ? r->img.height >> mip : 1;
}

void dx_view_rtv(ID3D12Resource* res, const D3D12_RENDER_TARGET_VIEW_DESC* d, dx_desc* out)
{
    dx_res* r = (dx_res*)res;
    uint32_t mip = 0, layer = 0;
    res_desc_target(out, r, DX_RTV);
    if (!r)
        return;
    if (d && d->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D) {
        mip = d->Texture2D.MipSlice;
    } else if (d && d->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) {
        mip = d->Texture2DArray.MipSlice;
        layer = d->Texture2DArray.FirstArraySlice;
    }
    res_view_target(r, RSX_VK_VIEW_RTV, d ? res_view_format(r, d->Format) : DXGI_FORMAT_UNKNOWN,
                    mip, layer, out);
}

void dx_view_dsv(ID3D12Resource* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* d, dx_desc* out)
{
    dx_res* r = (dx_res*)res;
    uint32_t mip = 0, layer = 0;
    res_desc_target(out, r, DX_DSV);
    if (!r)
        return;
    if (d) {
        out->read_only = (d->Flags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) != 0;
        if (d->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D) {
            mip = d->Texture2D.MipSlice;
        } else if (d->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY) {
            mip = d->Texture2DArray.MipSlice;
            layer = d->Texture2DArray.FirstArraySlice;
        }
    }
    res_view_target(r, RSX_VK_VIEW_DSV, DXGI_FORMAT_UNKNOWN, mip, layer, out);
}

/* ---- samplers ------------------------------------------------------------ */
/* rsx_vk_bind takes the console's wrap numbers: 1..4 as DirectX, 6 mirror once. */
static uint8_t res_wrap(D3D12_TEXTURE_ADDRESS_MODE m)
{
    return m == D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE ? 6u : (uint8_t)m;
}

VkSampler dx_sampler(D3D12_FILTER filter, D3D12_TEXTURE_ADDRESS_MODE u, D3D12_TEXTURE_ADDRESS_MODE v,
                     D3D12_TEXTURE_ADDRESS_MODE w, UINT aniso, D3D12_COMPARISON_FUNC cmp,
                     float bias, float min_lod, float max_lod, const float* border)
{
    rsx_vk_sampler_desc s;
    memset(&s, 0, sizeof s);
    s.min_filter = (uint8_t)(((unsigned)filter >> 4) & 1u);
    s.mag_filter = (uint8_t)(((unsigned)filter >> 2) & 1u);
    s.mip_filter = (uint8_t)((unsigned)filter & 1u);
    s.wrap_u = res_wrap(u);
    s.wrap_v = res_wrap(v);
    s.wrap_w = res_wrap(w);
    s.max_aniso = (filter & 0x40) ? (uint8_t)(aniso > 16u ? 16u : aniso) : 1u;
    if ((((unsigned)filter >> 7) & 3u) == 1u) {   /* a comparison filter */
        s.compare_enable = 1;
        s.compare_op = (uint8_t)((unsigned)cmp - 1u);   /* NEVER is 1 in DirectX, 0 in Vulkan */
    }
    s.mip_lod_bias = bias;
    s.min_lod = min_lod;
    s.max_lod = max_lod;
    if (border)
        memcpy(s.border_color, border, sizeof s.border_color);
    return rsx_vk_sampler_get(dx.bind, &s);
}

void dx_view_sampler(const D3D12_SAMPLER_DESC* d, dx_desc* out)
{
    memset(out, 0, sizeof *out);
    out->kind = DX_SMP;
    out->sampler = dx_sampler(d->Filter, d->AddressU, d->AddressV, d->AddressW, d->MaxAnisotropy,
                              d->ComparisonFunc, d->MipLODBias, d->MinLOD, d->MaxLOD, d->BorderColor);
}
