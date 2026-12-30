/*
 * ps3recomp - Vulkan stand-ins for DirectX 12: command lists and
 * ExecuteCommandLists. See rsx_vk_dx_int.h.
 *
 * A list records straight into a command buffer of its allocator. State is kept
 * and applied at each draw or dispatch. Dynamic rendering stays open only
 * between draws with the same targets. ResourceBarrier maps DirectX 12 image
 * states to optimal Vulkan layouts and narrow stage/access masks (COMMON stays
 * GENERAL). Whole-target clears defer into loadOp=CLEAR when safe.
 */
#include "rsx_vk_dx_int.h"

#define DX_LIST_RT         8u
#define DX_LIST_BATCH      32u
#define DX_LIST_CLEARS     4u
#define DX_LIST_COPY_TRACK 4u

enum { LIST_GFX = 0, LIST_CS = 1 };
enum { LIST_SYNC_COLOR = 1u, LIST_SYNC_DEPTH = 2u };

typedef struct list_clear_pend {
    dx_desc            d;
    VkImageAspectFlags aspects;
    VkClearValue       value;
} list_clear_pend;

typedef struct list_copy_dst {
    const dx_res* res;
    uint64_t      sub_mask;
    int           all;
} list_copy_dst;

typedef struct dx_list {
    ID3D12GraphicsCommandList1Vtbl* lpVtbl;
    volatile LONG   ref;
    VkCommandBuffer cmd;
    int             open;
    dx_alloc*       alloc;
    dx_pso*         pso;
    /* what cmd has bound now, per bind point */
    VkPipeline       bound[2];
    const dx_layout* layout[2];
    uint32_t         dirty[2];   /* root parameters set since the last bind, one bit each */
    unsigned long long n_draws;  /* added to dx.draws when the list is closed */
    ID3D12RootSignature* root[2];
    dx_arg           args[2][DX_MAX_PARAMS];
    D3D12_VIEWPORT   viewport;
    D3D12_RECT       scissor;
    D3D12_PRIMITIVE_TOPOLOGY topology;
    D3D12_VERTEX_BUFFER_VIEW vb[DX_MAX_VB];
    D3D12_INDEX_BUFFER_VIEW  ib;
    dx_desc          rt[DX_LIST_RT], ds;
    uint32_t         n_rt;
    int              has_ds;
    UINT             stencil_ref;
    float            blend[4], bounds[2];
    /* the open rendering */
    int              rendering, on_read_only;
    uint32_t         on_n, on_w, on_h;
    VkImageView      on_color[DX_LIST_RT], on_depth;
    /* attachment writes from closed render passes still awaiting sync */
    uint32_t         pending_attach_sync;
    /* whole-target clears waiting to merge into BeginRendering */
    list_clear_pend  clears[DX_LIST_CLEARS];
    uint32_t         n_clears;
    /* !keep_general image copy destinations awaiting WAW ordering */
    list_copy_dst    copy_dst[DX_LIST_COPY_TRACK];
    uint32_t         n_copy_dst;
    /* 3B/3C: cached descriptor bindings, graphics dynamic state & VB/IB */
    dx_bind_state    bind_state[2];
    uint8_t          have_vp, have_sc, have_sref, have_blend, have_bounds, have_ib;
    uint32_t         have_vb;
    D3D12_VIEWPORT   bound_vp;
    D3D12_RECT       bound_sc;
    UINT             bound_sref;
    float            bound_blend[4], bound_bounds[2];
    VkBuffer         bound_vb_buf[DX_MAX_VB], bound_ib_buf;
    VkDeviceSize     bound_vb_off[DX_MAX_VB], bound_vb_sz[DX_MAX_VB], bound_vb_stride[DX_MAX_VB], bound_ib_off;
    VkIndexType      bound_ib_type;
} dx_list;

static ID3D12GraphicsCommandList1Vtbl s_list_vt;

static dx_list* list_of(ID3D12GraphicsCommandList1* self) { return (dx_list*)self; }
static int list_recording(const dx_list* l) { return l->open && l->cmd; }

/* ---- barriers ------------------------------------------------------------ */
static void list_barrier_mem(dx_list* l, VkPipelineStageFlags2 src_st, VkAccessFlags2 src_acc,
                             VkPipelineStageFlags2 dst_st, VkAccessFlags2 dst_acc)
{
    const VkMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = src_st, .srcAccessMask = src_acc,
        .dstStageMask = dst_st, .dstAccessMask = dst_acc,
    };
    const VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b };
    dx.vk->fn.vkCmdPipelineBarrier2(l->cmd, &dep);
}

static void list_barrier_all(dx_list* l)
{
    list_barrier_mem(l, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                     VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    l->pending_attach_sync = 0;
    l->n_copy_dst = 0;
}

static void list_transfer_barrier(dx_list* l)
{
    list_barrier_mem(l, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                     VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    l->n_copy_dst = 0;
}

/* Tracks !keep_general image copy destinations and inserts a narrow WAW barrier
 * before overlapping writes to the same subresource (D3D12 orders them implicitly). */
static void list_copy_check(dx_list* l, const dx_res* res, uint32_t sub)
{
    uint32_t hit = UINT32_MAX;
    for (uint32_t i = 0; i < l->n_copy_dst; i++) {
        if (l->copy_dst[i].res != res)
            continue;
        if (l->copy_dst[i].all || sub >= 64u || (l->copy_dst[i].sub_mask & (1ull << sub))) {
            list_barrier_mem(l, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            l->n_copy_dst = 0;
            hit = UINT32_MAX;
            break;
        }
        hit = i;
    }
    if (hit == UINT32_MAX) {
        if (l->n_copy_dst == DX_LIST_COPY_TRACK) {
            list_barrier_mem(l, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            l->n_copy_dst = 0;
        }
        hit = l->n_copy_dst++;
        l->copy_dst[hit] = (list_copy_dst){ .res = res };
    }
    if (sub >= 64u) l->copy_dst[hit].all = 1;
    else            l->copy_dst[hit].sub_mask |= 1ull << sub;
}

/* Narrow sync for attachment writes left pending by list_end_rendering.
 * all_dst: 1 makes writes visible to ALL_COMMANDS (keep_general copies/dispatches). */
static void list_flush_attach_sync(dx_list* l, uint32_t mask, int all_dst)
{
    const uint32_t bits = l->pending_attach_sync & mask;
    if (!bits)
        return;
    VkPipelineStageFlags2 st = 0;
    VkAccessFlags2 wr = 0, rw = 0;
    if (bits & LIST_SYNC_COLOR) {
        st |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        wr |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        rw |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    }
    if (bits & LIST_SYNC_DEPTH) {
        st |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        wr |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        rw |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    list_barrier_mem(l, st, wr, all_dst ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : st,
                     all_dst ? (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) : rw);
    l->pending_attach_sync &= ~bits;
}

/* Dynamic rendering ends lazily: attachment sync defers until the next pass or close. */
static void list_end_rendering(dx_list* l)
{
    if (!l->rendering)
        return;
    dx.vk->fn.vkCmdEndRendering(l->cmd);
    l->rendering = 0;
    if (l->on_n)
        l->pending_attach_sync |= LIST_SYNC_COLOR;
    if (l->on_depth && !l->on_read_only)
        l->pending_attach_sync |= LIST_SYNC_DEPTH;
}

static void list_clear_standalone(dx_list* l, const dx_desc* d, VkImageAspectFlags aspects,
                                  const VkClearValue* value, UINT n, const D3D12_RECT* rects);
static void list_flush_clears(dx_list* l, const dx_res* only);

/* ---- the list itself ------------------------------------------------------ */
static HRESULT STDMETHODCALLTYPE list_query(ID3D12GraphicsCommandList1* self, REFIID riid, void** out)
{
    if (!out)
        return E_POINTER;
    if (!IsEqualGUID(riid, &IID_IUnknown) && !IsEqualGUID(riid, &IID_ID3D12Object) &&
        !IsEqualGUID(riid, &IID_ID3D12DeviceChild) && !IsEqualGUID(riid, &IID_ID3D12CommandList) &&
        !IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList) &&
        !IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList1)) {
        *out = NULL;
        return E_NOINTERFACE;
    }
    InterlockedIncrement(&list_of(self)->ref);
    *out = self;
    return S_OK;
}

static ULONG STDMETHODCALLTYPE list_addref(ID3D12GraphicsCommandList1* self)
{
    return (ULONG)InterlockedIncrement(&list_of(self)->ref);
}

static ULONG STDMETHODCALLTYPE list_release(ID3D12GraphicsCommandList1* self)
{
    const LONG n = InterlockedDecrement(&list_of(self)->ref);
    if (!n)
        free(list_of(self));   /* the command buffer belongs to the allocator */
    return (ULONG)n;
}

static HRESULT STDMETHODCALLTYPE list_set_name(ID3D12GraphicsCommandList1* self, LPCWSTR name)
{
    (void)self; (void)name;
    return S_OK;
}

static D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE list_type(ID3D12GraphicsCommandList1* self)
{
    (void)self;
    return D3D12_COMMAND_LIST_TYPE_DIRECT;
}

static HRESULT list_start(dx_list* l, dx_alloc* a, dx_pso* pso)
{
    VkCommandBuffer cmd = dx_alloc_cmd(a);
    if (!cmd)
        return E_FAIL;
    ID3D12GraphicsCommandList1Vtbl* vt = l->lpVtbl;
    const LONG ref = l->ref;
    memset(l, 0, sizeof *l);
    l->lpVtbl = vt;
    l->ref = ref;
    l->cmd = cmd;
    l->open = 1;
    l->alloc = a;
    l->pso = pso;
    for (int i = 0; i < 4; i++)
        l->blend[i] = 1.0f;   /* the DirectX 12 defaults */
    l->bounds[1] = 1.0f;
    list_barrier_all(l);      /* after everything submitted before */
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE list_reset(ID3D12GraphicsCommandList1* self, ID3D12CommandAllocator* alloc,
                                            ID3D12PipelineState* pso)
{
    dx_list* l = list_of(self);
    if (l->open || !alloc)
        return E_FAIL;
    return list_start(l, (dx_alloc*)alloc, (dx_pso*)pso);
}

/* The allocator's counts since the last close: threads that record at the same time do not share them. */
static void list_add_stats(dx_alloc* a)
{
    InterlockedAdd64((volatile LONG64*)&dx.stat_cache_hit, (LONG64)a->n_hit);
    InterlockedAdd64((volatile LONG64*)&dx.stat_cache_miss, (LONG64)a->n_miss);
    InterlockedAdd64((volatile LONG64*)&dx.stat_bind_skip, (LONG64)a->n_skip);
    InterlockedAdd64((volatile LONG64*)&dx.stat_bind_call, (LONG64)a->n_bind);
    a->n_hit = a->n_miss = a->n_skip = a->n_bind = 0;
}

static HRESULT STDMETHODCALLTYPE list_close(ID3D12GraphicsCommandList1* self)
{
    dx_list* l = list_of(self);
    if (!list_recording(l))
        return E_FAIL;
    list_flush_clears(l, NULL);
    list_end_rendering(l);
    list_flush_attach_sync(l, LIST_SYNC_COLOR | LIST_SYNC_DEPTH, 0);
    /* a fence wait alone does not make transfer/query writes visible to the processor */
    list_barrier_mem(l, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    l->open = 0;
    InterlockedAdd64((volatile LONG64*)&dx.draws, (LONG64)l->n_draws);
    l->n_draws = 0;
    list_add_stats(l->alloc);
    if (dx.vk->fn.vkEndCommandBuffer(l->cmd) != VK_SUCCESS) {
        DX_LOG("vkEndCommandBuffer failed for a command list\n");
        l->cmd = VK_NULL_HANDLE;
        return E_FAIL;
    }
    return S_OK;
}

/* ---- state ---------------------------------------------------------------- */
static void STDMETHODCALLTYPE list_set_pso(ID3D12GraphicsCommandList1* self, ID3D12PipelineState* pso)
{
    list_of(self)->pso = (dx_pso*)pso;
}

static void STDMETHODCALLTYPE list_set_heaps(ID3D12GraphicsCommandList1* self, UINT n,
                                             ID3D12DescriptorHeap* const* heaps)
{
    (void)self; (void)n; (void)heaps;   /* handles are pointers to descriptors */
}

static void list_root(dx_list* l, int k, ID3D12RootSignature* rs)
{
    if (l->root[k] == rs)
        return;
    l->root[k] = rs;
    memset(l->args[k], 0, sizeof l->args[k]);
    l->dirty[k] = ~0u;
}

static dx_arg* list_arg(dx_list* l, int k, UINT i)
{
    if (i >= DX_MAX_PARAMS)
        return NULL;
    l->dirty[k] |= 1u << i;
    return &l->args[k][i];
}

static void list_table(dx_list* l, int k, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h)
{
    dx_arg* a = list_arg(l, k, i);
    if (a)
        a->table = (const dx_desc*)(uintptr_t)h.ptr;
}

static void list_view(dx_list* l, int k, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    dx_arg* a = list_arg(l, k, i);
    if (a)
        a->va = va;
}

static void list_constants(dx_list* l, int k, UINT i, UINT n, const void* data, UINT at)
{
    if (!data || at > DX_MAX_CONST || n > DX_MAX_CONST - at) {
        DX_NOT_DONE("more than %u root constants\n", DX_MAX_CONST);
        return;
    }
    dx_arg* a = list_arg(l, k, i);
    if (!a)
        return;
    memcpy(a->constants + at, data, (size_t)n * 4u);
    if (a->n_const < at + n)
        a->n_const = at + n;
}

#define LIST_ROOT_METHODS(name, k) \
    static void STDMETHODCALLTYPE list_##name##_root(ID3D12GraphicsCommandList1* s, ID3D12RootSignature* r) \
        { list_root(list_of(s), k, r); } \
    static void STDMETHODCALLTYPE list_##name##_table(ID3D12GraphicsCommandList1* s, UINT i, \
        D3D12_GPU_DESCRIPTOR_HANDLE h) { list_table(list_of(s), k, i, h); } \
    static void STDMETHODCALLTYPE list_##name##_constant(ID3D12GraphicsCommandList1* s, UINT i, UINT v, UINT at) \
        { list_constants(list_of(s), k, i, 1, &v, at); } \
    static void STDMETHODCALLTYPE list_##name##_constants(ID3D12GraphicsCommandList1* s, UINT i, UINT n, \
        const void* d, UINT at) { list_constants(list_of(s), k, i, n, d, at); } \
    static void STDMETHODCALLTYPE list_##name##_view(ID3D12GraphicsCommandList1* s, UINT i, \
        D3D12_GPU_VIRTUAL_ADDRESS va) { list_view(list_of(s), k, i, va); }
LIST_ROOT_METHODS(gfx, LIST_GFX)
LIST_ROOT_METHODS(cs, LIST_CS)

static void STDMETHODCALLTYPE list_viewports(ID3D12GraphicsCommandList1* self, UINT n, const D3D12_VIEWPORT* v)
{
    if (n > 1)
        DX_NOT_DONE("more than one viewport\n");
    if (n && v)
        list_of(self)->viewport = v[0];
}

static void STDMETHODCALLTYPE list_scissors(ID3D12GraphicsCommandList1* self, UINT n, const D3D12_RECT* r)
{
    if (n && r)
        list_of(self)->scissor = r[0];
}

static void STDMETHODCALLTYPE list_topology(ID3D12GraphicsCommandList1* self, D3D12_PRIMITIVE_TOPOLOGY t)
{
    list_of(self)->topology = t;
}

static void STDMETHODCALLTYPE list_vertex_buffers(ID3D12GraphicsCommandList1* self, UINT start, UINT n,
                                                  const D3D12_VERTEX_BUFFER_VIEW* v)
{
    dx_list* l = list_of(self);
    for (UINT i = 0; i < n && start + i < DX_MAX_VB; i++) {
        if (v)
            l->vb[start + i] = v[i];
        else
            memset(&l->vb[start + i], 0, sizeof l->vb[0]);
    }
}

static void STDMETHODCALLTYPE list_index_buffer(ID3D12GraphicsCommandList1* self, const D3D12_INDEX_BUFFER_VIEW* v)
{
    dx_list* l = list_of(self);
    if (v)
        l->ib = *v;
    else
        memset(&l->ib, 0, sizeof l->ib);
}

static void STDMETHODCALLTYPE list_targets_set(ID3D12GraphicsCommandList1* self, UINT n,
        const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL one_range, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv)
{
    dx_list* l = list_of(self);
    l->n_rt = n > DX_LIST_RT ? DX_LIST_RT : n;
    memset(l->rt, 0, sizeof l->rt);
    for (uint32_t i = 0; rts && i < l->n_rt; i++) {   /* read now, as DirectX 12 does */
        const dx_desc* d = one_range ? (const dx_desc*)rts[0].ptr + i : (const dx_desc*)rts[i].ptr;
        if (d && d->kind == DX_RTV)
            l->rt[i] = *d;
    }
    l->has_ds = 0;
    if (dsv && dsv->ptr && ((const dx_desc*)dsv->ptr)->kind == DX_DSV) {
        l->ds = *(const dx_desc*)dsv->ptr;
        l->has_ds = 1;
    }
}

static void STDMETHODCALLTYPE list_stencil_ref(ID3D12GraphicsCommandList1* self, UINT ref)
{
    list_of(self)->stencil_ref = ref;
}

static void STDMETHODCALLTYPE list_blend_factor(ID3D12GraphicsCommandList1* self, const FLOAT f[4])
{
    dx_list* l = list_of(self);
    for (int i = 0; i < 4; i++)
        l->blend[i] = f ? f[i] : 1.0f;
}

static float list_unit(float v) { return v > 0.0f ? v < 1.0f ? v : 1.0f : 0.0f; }

static void STDMETHODCALLTYPE list_depth_bounds(ID3D12GraphicsCommandList1* self, FLOAT lo, FLOAT hi)
{
    dx_list* l = list_of(self);
    l->bounds[0] = list_unit(lo);
    l->bounds[1] = list_unit(hi);
}

/* ---- drawing -------------------------------------------------------------- */

/* Opens rendering with the bound targets the pipeline writes. 0: open. */
static int list_begin(dx_list* l, const dx_pso* p)
{
    VkImageView color[DX_LIST_RT] = {0};
    VkImageView depth = VK_NULL_HANDLE;
    uint32_t w = UINT32_MAX, h = UINT32_MAX;
    for (uint32_t i = 0; i < p->n_color; i++) {
        if (!p->has_color[i])
            continue;
        const dx_desc* d = &l->rt[i];
        if (i >= l->n_rt || !d->view || !dx_desc_live(d)) {
            DX_NOT_DONE("a draw with no target for an output of its pipeline\n");
            return -1;
        }
        color[i] = d->view;
        w = d->width < w ? d->width : w;
        h = d->height < h ? d->height : h;
    }
    if (p->has_depth) {
        if (!l->has_ds || !l->ds.view || !dx_desc_live(&l->ds)) {
            DX_NOT_DONE("a pipeline with depth drawn without a depth target\n");
            return -1;
        }
        depth = l->ds.view;
        w = l->ds.width < w ? l->ds.width : w;
        h = l->ds.height < h ? l->ds.height : h;
    }
    if (w == UINT32_MAX) {
        DX_NOT_DONE("draws without any target\n");
        return -1;
    }
    const int read_only = depth && l->ds.read_only;
    if (l->rendering && l->on_n == p->n_color && l->on_depth == depth && l->on_read_only == read_only &&
        l->on_w == w && l->on_h == h && !memcmp(l->on_color, color, sizeof color))
        return 0;
    list_end_rendering(l);

    VkRenderingAttachmentInfo col[DX_LIST_RT];
    memset(col, 0, sizeof col);
    for (uint32_t i = 0; i < p->n_color; i++) {
        col[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        col[i].imageView = color[i];
        col[i].imageLayout = (color[i] && l->rt[i].res->keep_general)
            ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        col[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        col[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    const VkImageLayout ds_layout = !depth ? VK_IMAGE_LAYOUT_UNDEFINED
        : l->ds.res->keep_general ? VK_IMAGE_LAYOUT_GENERAL
        : read_only ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                    : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkRenderingAttachmentInfo dep = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = depth,
        .imageLayout = ds_layout,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = read_only ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingAttachmentInfo stencil = dep;
    /* Guard #6: fold pending whole-target clears into loadOp=CLEAR only when
     * renderArea matches the full target; flush conflicting/unbound-DSV clears first. */
    if (l->n_clears) {
        list_clear_pend flush[DX_LIST_CLEARS];
        uint32_t n_flush = 0, keep = 0;
        for (uint32_t k = 0; k < l->n_clears; k++) {
            const list_clear_pend* c = &l->clears[k];
            if (!dx_desc_live(&c->d))
                continue;
            const int same_sz = c->d.width == w && c->d.height == h;
            int consumed = 0, conflict = c->d.res->keep_general;
            if (c->aspects == VK_IMAGE_ASPECT_COLOR_BIT) {
                for (uint32_t i = 0; i < p->n_color; i++) {
                    if (color[i] && color[i] == c->d.view && same_sz) {
                        col[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                        col[i].clearValue = c->value;
                        consumed = 1;
                    } else if (color[i] && l->rt[i].res == c->d.res)
                        conflict = 1;
                }
            } else if (depth && depth == c->d.view && !read_only && same_sz) {
                if (c->aspects & VK_IMAGE_ASPECT_DEPTH_BIT) {
                    dep.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                    dep.clearValue.depthStencil.depth = c->value.depthStencil.depth;
                }
                if (c->aspects & VK_IMAGE_ASPECT_STENCIL_BIT) {
                    stencil.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                    stencil.clearValue.depthStencil.stencil = c->value.depthStencil.stencil;
                }
                consumed = 1;
            } else
                conflict = 1;   /* !p->has_depth, read-only DSV, or renderArea differs */
            if (!consumed) {
                if (conflict) flush[n_flush++] = *c;
                else          l->clears[keep++] = *c;
            }
        }
        l->n_clears = keep;
        int flushed_gen = 0;
        for (uint32_t k = 0; k < n_flush; k++) {
            list_clear_standalone(l, &flush[k].d, flush[k].aspects, &flush[k].value, 0, NULL);
            if (flush[k].d.res->keep_general)
                flushed_gen = 1;
        }
        if (flushed_gen)
            list_flush_attach_sync(l, LIST_SYNC_COLOR | LIST_SYNC_DEPTH, 1);
    }
    list_flush_attach_sync(l, (p->n_color ? LIST_SYNC_COLOR : 0u) | (depth ? LIST_SYNC_DEPTH : 0u), 0);
    const int has_stencil = depth && (l->ds.res->img.format.aspects & VK_IMAGE_ASPECT_STENCIL_BIT);
    const VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { { 0, 0 }, { w, h } },
        .layerCount = 1,
        .colorAttachmentCount = p->n_color,
        .pColorAttachments = col,
        .pDepthAttachment = depth ? &dep : NULL,
        .pStencilAttachment = has_stencil ? &stencil : NULL,
    };
    dx.vk->fn.vkCmdBeginRendering(l->cmd, &ri);
    l->rendering = 1;
    l->on_n = p->n_color;
    l->on_w = w;
    l->on_h = h;
    l->on_depth = depth;
    l->on_read_only = read_only;
    memcpy(l->on_color, color, sizeof color);
    return 0;
}

/* Pipeline and descriptor sets of one bind point. 0: bound. */
static int list_pipeline(dx_list* l, int k, const dx_pso* p)
{
    const VkPipelineBindPoint point = k == LIST_CS ? VK_PIPELINE_BIND_POINT_COMPUTE
                                                   : VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (l->bound[k] != p->vk.pipeline) {
        dx.vk->fn.vkCmdBindPipeline(l->cmd, point, p->vk.pipeline);
        l->bound[k] = p->vk.pipeline;
        if (k == LIST_GFX) {
            /* Guard #8a (Vulkan §10.9): switching to a PSO without a dynamic state disturbs it. */
            if (!p->vk.depth_bounds)
                l->have_bounds = 0;
            if (!p->vb_mask)
                l->have_vb = 0;
        }
    }
    if (l->layout[k] != p->layout || l->dirty[k]) {
        if (dx_bind_cached(l->alloc, l->cmd, point, p->layout, l->args[k], &l->bind_state[k], l->dirty[k]))
            return -1;
        l->layout[k] = p->layout;
        l->dirty[k] = 0;
    }
    return 0;
}

static int list_vertex_input(dx_list* l, const dx_pso* p)
{
    for (uint32_t s = 0; s < DX_MAX_VB; s++) {
        const uint32_t bit = 1u << s;
        if (!(p->vb_mask & bit))
            continue;
        const D3D12_VERTEX_BUFFER_VIEW* v = &l->vb[s];
        VkDeviceSize off = 0, size = VK_WHOLE_SIZE, stride = 0;
        VkBuffer buf = VK_NULL_HANDLE;
        const dx_res* r = v->BufferLocation ? dx_res_from_va(v->BufferLocation, &off) : NULL;
        if (r && off < r->buf.size && v->SizeInBytes) {
            buf = r->buf.handle;
            size = v->SizeInBytes < r->buf.size - off ? v->SizeInBytes : r->buf.size - off;
            stride = v->StrideInBytes;
        } else {
            off = 0;
            if (!dx.vk->has_null_descriptor) {
                DX_NOT_DONE("an empty vertex buffer on a card without null descriptors\n");
                return -1;
            }
        }
        if (!(l->have_vb & bit) || l->bound_vb_buf[s] != buf || l->bound_vb_off[s] != off ||
            l->bound_vb_sz[s] != size || l->bound_vb_stride[s] != stride) {
            dx.vk->fn.vkCmdBindVertexBuffers2(l->cmd, s, 1, &buf, &off, &size, &stride);
            l->have_vb |= bit;
            l->bound_vb_buf[s] = buf; l->bound_vb_off[s] = off;
            l->bound_vb_sz[s] = size; l->bound_vb_stride[s] = stride;
        }
    }
    return 0;
}

/* 0: draw now. 1: there is nothing to draw. -1: the draw is skipped. */
static int list_prepare_draw(dx_list* l)
{
    const dx_pso* p = l->pso;
    if (!list_recording(l))
        return -1;
    if (!p || p->compute) {
        DX_NOT_DONE("a draw without a graphics pipeline\n");
        return -1;
    }
    if (l->topology != D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
        DX_NOT_DONE("primitive topology %d\n", (int)l->topology);
        return -1;
    }
    if (!(l->viewport.Width > 0.0f && l->viewport.Height > 0.0f))
        return 1;
    if (list_begin(l, p) || list_pipeline(l, LIST_GFX, p) || list_vertex_input(l, p))
        return -1;
    D3D12_VIEWPORT view = l->viewport;
    view.MinDepth = list_unit(view.MinDepth);
    view.MaxDepth = list_unit(view.MaxDepth);
    if (!l->have_vp || memcmp(&l->bound_vp, &view, sizeof view)) {
        const VkViewport vp = { view.TopLeftX, view.TopLeftY + view.Height, view.Width, -view.Height,
                                view.MinDepth, view.MaxDepth };
        dx.vk->fn.vkCmdSetViewport(l->cmd, 0, 1, &vp);
        l->bound_vp = view; l->have_vp = 1;
    }
    if (!l->have_sc || memcmp(&l->bound_sc, &l->scissor, sizeof l->scissor)) {
        const int32_t x = l->scissor.left > 0 ? (int32_t)l->scissor.left : 0;
        const int32_t y = l->scissor.top > 0 ? (int32_t)l->scissor.top : 0;
        const VkRect2D sc = { { x, y },
            { l->scissor.right > x ? (uint32_t)(l->scissor.right - x) : 0u,
              l->scissor.bottom > y ? (uint32_t)(l->scissor.bottom - y) : 0u } };
        dx.vk->fn.vkCmdSetScissor(l->cmd, 0, 1, &sc);
        l->bound_sc = l->scissor; l->have_sc = 1;
    }
    if (!l->have_sref || l->bound_sref != l->stencil_ref) {
        dx.vk->fn.vkCmdSetStencilReference(l->cmd, VK_STENCIL_FACE_FRONT_AND_BACK, l->stencil_ref);
        l->bound_sref = l->stencil_ref; l->have_sref = 1;
    }
    if (!l->have_blend || memcmp(l->bound_blend, l->blend, sizeof l->blend)) {
        dx.vk->fn.vkCmdSetBlendConstants(l->cmd, l->blend);
        memcpy(l->bound_blend, l->blend, sizeof l->blend); l->have_blend = 1;
    }
    if (p->vk.depth_bounds && (!l->have_bounds || l->bound_bounds[0] != l->bounds[0] ||
                               l->bound_bounds[1] != l->bounds[1])) {
        dx.vk->fn.vkCmdSetDepthBounds(l->cmd, l->bounds[0], l->bounds[1]);
        l->bound_bounds[0] = l->bounds[0]; l->bound_bounds[1] = l->bounds[1]; l->have_bounds = 1;
    }
    return 0;
}

static void list_count(unsigned long long* n) { InterlockedIncrement64((volatile LONG64*)n); }

static void STDMETHODCALLTYPE list_draw(ID3D12GraphicsCommandList1* self, UINT vertices, UINT instances,
                                        UINT first_vertex, UINT first_instance)
{
    dx_list* l = list_of(self);
    const int rc = list_prepare_draw(l);
    if (rc) {
        if (rc < 0)
            list_count(&dx.draws_skipped);
        return;
    }
    dx.vk->fn.vkCmdDraw(l->cmd, vertices, instances, first_vertex, first_instance);
    l->n_draws++;
}

static void STDMETHODCALLTYPE list_draw_indexed(ID3D12GraphicsCommandList1* self, UINT indices, UINT instances,
        UINT first_index, INT base_vertex, UINT first_instance)
{
    dx_list* l = list_of(self);
    const int rc = list_prepare_draw(l);
    if (rc) {
        if (rc < 0)
            list_count(&dx.draws_skipped);
        return;
    }
    VkDeviceSize off = 0;
    const dx_res* r = l->ib.BufferLocation ? dx_res_from_va(l->ib.BufferLocation, &off) : NULL;
    if (!r || off >= r->buf.size) {
        DX_NOT_DONE("an indexed draw without an index buffer\n");
        list_count(&dx.draws_skipped);
        return;
    }
    const VkIndexType itype = l->ib.Format == DXGI_FORMAT_R32_UINT ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    if (!l->have_ib || l->bound_ib_buf != r->buf.handle || l->bound_ib_off != off || l->bound_ib_type != itype) {
        dx.vk->fn.vkCmdBindIndexBuffer(l->cmd, r->buf.handle, off, itype);
        l->bound_ib_buf = r->buf.handle; l->bound_ib_off = off; l->bound_ib_type = itype; l->have_ib = 1;
    }
    dx.vk->fn.vkCmdDrawIndexed(l->cmd, indices, instances, first_index, base_vertex, first_instance);
    l->n_draws++;
}

static void STDMETHODCALLTYPE list_dispatch(ID3D12GraphicsCommandList1* self, UINT x, UINT y, UINT z)
{
    dx_list* l = list_of(self);
    const dx_pso* p = l->pso;
    if (!list_recording(l))
        return;
    if (!p || !p->compute) {
        DX_NOT_DONE("a dispatch without a compute pipeline\n");
        return;
    }
    list_flush_clears(l, NULL);
    list_end_rendering(l);
    if (l->pending_attach_sync && p->layout) {
        for (uint32_t i = 0; i < p->layout->n && l->pending_attach_sync; i++) {
            const dx_binding* b = &p->layout->b[i];
            for (uint32_t e = 0; e < b->count && l->pending_attach_sync; e++) {
                const dx_desc* d = dx_binding_image(b, e, l->args[LIST_CS]);
                if (d && d->res->keep_general)
                    list_flush_attach_sync(l, LIST_SYNC_COLOR | LIST_SYNC_DEPTH, 1);
            }
        }
    }
    if (!list_pipeline(l, LIST_CS, p))
        dx.vk->fn.vkCmdDispatch(l->cmd, x, y, z);
}

/* ---- subresources, barriers and clears ------------------------------------ */
typedef struct list_sub {
    uint32_t mip, layer, w, h, d;
    VkImageAspectFlags aspect;
} list_sub;

/* A DirectX subresource number; plane 1 of a depth texture is the stencil. */
static int list_subresource(const dx_res* r, UINT sub, list_sub* out)
{
    const uint32_t mips = r->img.mips, layers = r->img.layers;
    const uint32_t plane = sub / (mips * layers);
    out->mip = sub % mips;
    out->layer = (sub / mips) % layers;
    out->w = r->img.width >> out->mip ? r->img.width >> out->mip : 1u;
    out->h = r->img.height >> out->mip ? r->img.height >> out->mip : 1u;
    out->d = r->img.depth >> out->mip ? r->img.depth >> out->mip : 1u;
    out->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    if (r->img.format.aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
        out->aspect = plane ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    return plane > 1u || (plane && !(r->img.format.aspects & VK_IMAGE_ASPECT_STENCIL_BIT)) ? -1 : 0;
}

static int list_state_is_write(D3D12_RESOURCE_STATES s)
{
    return (s & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                 D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_COPY_DEST |
                 D3D12_RESOURCE_STATE_STREAM_OUT | D3D12_RESOURCE_STATE_RESOLVE_DEST)) != 0;
}

typedef struct list_mem_bar {
    VkPipelineStageFlags2 src_st, dst_st;
    VkAccessFlags2        src_acc, dst_acc;
} list_mem_bar;

static void list_mem_add(list_mem_bar* m, VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
                         VkPipelineStageFlags2 ds, VkAccessFlags2 da)
{
    m->src_st |= ss; m->src_acc |= sa; m->dst_st |= ds; m->dst_acc |= da;
}

static void list_flush_barriers(dx_list* l, const VkImageMemoryBarrier2* imgs, uint32_t* n_img,
                                list_mem_bar* m)
{
    const int has_mem = m->src_st != 0;
    if (!*n_img && !has_mem)
        return;
    if (l->rendering)
        list_end_rendering(l);
    const VkMemoryBarrier2 mem = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = m->src_st, .srcAccessMask = m->src_acc,
        .dstStageMask = m->dst_st, .dstAccessMask = m->dst_acc,
    };
    const VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = has_mem ? 1u : 0u, .pMemoryBarriers = has_mem ? &mem : NULL,
        .imageMemoryBarrierCount = *n_img, .pImageMemoryBarriers = *n_img ? imgs : NULL,
    };
    dx.vk->fn.vkCmdPipelineBarrier2(l->cmd, &dep);
    /* Guard #5: never clear pending_attach_sync on per-image or narrow barriers. */
    if (has_mem && (m->src_st & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT) &&
        (m->dst_st & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT))
        l->pending_attach_sync = 0;
    const VkPipelineStageFlags2 xfer = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    const VkAccessFlags2 xwr = VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    if (has_mem && (m->src_st & xfer) && (m->dst_st & xfer) && (m->src_acc & xwr) && (m->dst_acc & xwr))
        l->n_copy_dst = 0;
    *n_img = 0;
    memset(m, 0, sizeof *m);
}

static void STDMETHODCALLTYPE list_resource_barrier(ID3D12GraphicsCommandList1* self, UINT n,
                                                    const D3D12_RESOURCE_BARRIER* b)
{
    dx_list* l = list_of(self);
    if (!n || !b || !list_recording(l))
        return;
    for (UINT i = 0; i < n && l->n_clears; i++) {
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            const dx_res* r = (const dx_res*)b[i].Transition.pResource;
            if (r && !r->is_buffer && !(b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY))
                list_flush_clears(l, r);
        } else
            list_flush_clears(l, b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV
                                 ? (const dx_res*)b[i].UAV.pResource : NULL);
    }
    VkImageMemoryBarrier2 imgs[DX_LIST_BATCH];
    uint32_t n_img = 0;
    list_mem_bar m = {0};
    const VkPipelineStageFlags2 uav_st = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
    for (UINT i = 0; i < n; i++) {
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && b[i].UAV.pResource) {
            list_mem_add(&m, uav_st, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, uav_st,
                         VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            continue;
        }
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
            (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY))
            continue;
        const dx_res* r = b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION
            ? (const dx_res*)b[i].Transition.pResource : NULL;
        if (!r) {
            list_mem_add(&m, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
            continue;
        }
        VkPipelineStageFlags2 src_st, dst_st;
        VkAccessFlags2 src_wr, dst_rw, unused;
        dx_state_sync(b[i].Transition.StateBefore, r->is_swap, &src_st, &src_wr, &unused);
        dx_state_sync(b[i].Transition.StateAfter, r->is_swap, &dst_st, &unused, &dst_rw);
        const VkImageLayout old_l = r->is_buffer ? VK_IMAGE_LAYOUT_UNDEFINED
                                                 : dx_state_layout(b[i].Transition.StateBefore, r);
        const VkImageLayout new_l = r->is_buffer ? VK_IMAGE_LAYOUT_UNDEFINED
                                                 : dx_state_layout(b[i].Transition.StateAfter, r);
        if (r->is_buffer || old_l == new_l) {
            if (list_state_is_write(b[i].Transition.StateBefore) ||
                list_state_is_write(b[i].Transition.StateAfter) || src_st != dst_st)
                list_mem_add(&m, src_st, src_wr, dst_st, dst_rw);
            continue;
        }
        if (n_img == DX_LIST_BATCH)
            list_flush_barriers(l, imgs, &n_img, &m);
        VkImageSubresourceRange range = {
            r->img.format.aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
        if (b[i].Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
            list_sub sub;
            if (!list_subresource(r, b[i].Transition.Subresource, &sub)) {
                /* Guard #1 (03320): depth+stencil aspects always transition together. */
                range.aspectMask = (r->img.format.aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
                    ? r->img.format.aspects : sub.aspect;
                range.baseMipLevel = sub.mip; range.levelCount = 1;
                range.baseArrayLayer = sub.layer; range.layerCount = 1;
            }
        }
        imgs[n_img++] = (VkImageMemoryBarrier2){
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = src_st, .srcAccessMask = src_wr,
            .dstStageMask = dst_st, .dstAccessMask = dst_rw,
            .oldLayout = old_l, .newLayout = new_l,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = r->img.handle, .subresourceRange = range,
        };
        for (uint32_t j = 0; j < l->n_copy_dst; j++) {
            if (l->copy_dst[j].res != r)
                continue;
            if (b[i].Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
                l->copy_dst[j] = l->copy_dst[--l->n_copy_dst];
            else if (b[i].Transition.Subresource < 64u)
                l->copy_dst[j].sub_mask &= ~(1ull << b[i].Transition.Subresource);
            break;
        }
    }
    list_flush_barriers(l, imgs, &n_img, &m);
}

static void list_clear_rects(dx_list* l, uint32_t w, uint32_t h, const VkClearAttachment* what,
                             UINT n, const D3D12_RECT* rects)
{
    for (UINT i = 0; i < (n ? n : 1u); i++) {
        LONG x0 = 0, y0 = 0, x1 = (LONG)w, y1 = (LONG)h;
        if (n && rects) {
            if (rects[i].left > x0) x0 = rects[i].left;
            if (rects[i].top > y0) y0 = rects[i].top;
            if (rects[i].right < x1) x1 = rects[i].right;
            if (rects[i].bottom < y1) y1 = rects[i].bottom;
        }
        if (x1 <= x0 || y1 <= y0)
            continue;
        const VkClearRect area = {
            .rect = { { (int32_t)x0, (int32_t)y0 }, { (uint32_t)(x1 - x0), (uint32_t)(y1 - y0) } },
            .layerCount = 1,
        };
        dx.vk->fn.vkCmdClearAttachments(l->cmd, 1, what, 1, &area);
    }
}

/* Standalone BeginRendering+EndRendering clear: LOAD_OP_CLEAR when !n, else ClearAttachments. */
static void list_clear_standalone(dx_list* l, const dx_desc* d, VkImageAspectFlags aspects,
                                  const VkClearValue* value, UINT n, const D3D12_RECT* rects)
{
    if (!dx_desc_live(d))
        return;
    const int color = aspects == VK_IMAGE_ASPECT_COLOR_BIT;
    const int fast = !(n && rects);
    list_flush_attach_sync(l, color ? LIST_SYNC_COLOR : LIST_SYNC_DEPTH, 0);
    const VkImageAspectFlags has = d->res->img.format.aspects;
    const VkImageLayout layout = d->res->keep_general ? VK_IMAGE_LAYOUT_GENERAL
        : color ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkRenderingAttachmentInfo base = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = d->view, .imageLayout = layout,
        .loadOp = fast ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = *value,
    };
    VkRenderingAttachmentInfo dep = base, stn = base;
    if (!(aspects & VK_IMAGE_ASPECT_DEPTH_BIT)) dep.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    if (!(aspects & VK_IMAGE_ASPECT_STENCIL_BIT)) stn.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    const VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { { 0, 0 }, { d->width, d->height } }, .layerCount = 1,
        .colorAttachmentCount = color ? 1u : 0u, .pColorAttachments = color ? &base : NULL,
        .pDepthAttachment = !color && (has & VK_IMAGE_ASPECT_DEPTH_BIT) ? &dep : NULL,
        .pStencilAttachment = !color && (has & VK_IMAGE_ASPECT_STENCIL_BIT) ? &stn : NULL,
    };
    dx.vk->fn.vkCmdBeginRendering(l->cmd, &ri);
    if (!fast) {
        const VkClearAttachment what = { .aspectMask = aspects, .colorAttachment = 0, .clearValue = *value };
        list_clear_rects(l, d->width, d->height, &what, n, rects);
    }
    dx.vk->fn.vkCmdEndRendering(l->cmd);
    l->pending_attach_sync |= color ? LIST_SYNC_COLOR : LIST_SYNC_DEPTH;
}

static void list_flush_clears(dx_list* l, const dx_res* only)
{
    if (!l->n_clears)
        return;
    if (only) {
        uint32_t i = 0;
        while (i < l->n_clears && l->clears[i].d.res != only)
            i++;
        if (i == l->n_clears)
            return;
    }
    list_end_rendering(l);
    uint32_t keep = 0;
    for (uint32_t i = 0; i < l->n_clears; i++) {
        if (!only || l->clears[i].d.res == only)
            list_clear_standalone(l, &l->clears[i].d, l->clears[i].aspects, &l->clears[i].value, 0, NULL);
        else
            l->clears[keep++] = l->clears[i];
    }
    l->n_clears = keep;
}

static void list_clear(dx_list* l, const dx_desc* d, VkImageAspectFlags aspects, const VkClearValue* value,
                       UINT n, const D3D12_RECT* rects)
{
    if (!list_recording(l) || !d || !d->view || !dx_desc_live(d) || !aspects)
        return;
    if (!rects)
        n = 0;
    const int color = aspects == VK_IMAGE_ASPECT_COLOR_BIT;
    const int whole = !n || (n == 1 && rects[0].left <= 0 && rects[0].top <= 0 &&
                             rects[0].right >= (LONG)d->width && rects[0].bottom >= (LONG)d->height);
    if (l->rendering) {
        uint32_t att = UINT32_MAX;
        if (color) {
            for (uint32_t i = 0; i < l->on_n; i++)
                if (l->on_color[i] == d->view) { att = i; break; }
        } else if (l->on_depth == d->view && !l->on_read_only)
            att = 0;
        int fits = att != UINT32_MAX && (!whole || (l->on_w == d->width && l->on_h == d->height));
        for (UINT i = 0; !whole && i < n && fits; i++) {
            const LONG x1 = rects[i].right < (LONG)d->width ? rects[i].right : (LONG)d->width;
            const LONG y1 = rects[i].bottom < (LONG)d->height ? rects[i].bottom : (LONG)d->height;
            if (x1 > (LONG)l->on_w || y1 > (LONG)l->on_h)
                fits = 0;
        }
        if (fits)
            list_flush_clears(l, d->res);
        if (fits && l->rendering) {
            const VkClearAttachment what = { .aspectMask = aspects, .colorAttachment = att,
                                             .clearValue = *value };
            list_clear_rects(l, d->width, d->height, &what, n, rects);
            return;
        }
        list_end_rendering(l);
    }
    if (whole) {
        for (uint32_t i = 0; i < l->n_clears; i++) {
            if (l->clears[i].d.view != d->view || l->clears[i].d.serial != d->serial)
                continue;
            l->clears[i].aspects |= aspects;
            if (color) l->clears[i].value = *value;
            else {
                if (aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
                    l->clears[i].value.depthStencil.depth = value->depthStencil.depth;
                if (aspects & VK_IMAGE_ASPECT_STENCIL_BIT)
                    l->clears[i].value.depthStencil.stencil = value->depthStencil.stencil;
            }
            return;
        }
        list_flush_clears(l, d->res);
        if (l->n_clears == DX_LIST_CLEARS)
            list_flush_clears(l, NULL);
        l->clears[l->n_clears++] = (list_clear_pend){ *d, aspects, *value };
        return;
    }
    list_flush_clears(l, d->res);
    list_clear_standalone(l, d, aspects, value, n, rects);
}

static void STDMETHODCALLTYPE list_clear_rtv(ID3D12GraphicsCommandList1* self, D3D12_CPU_DESCRIPTOR_HANDLE h,
        const FLOAT color[4], UINT n, const D3D12_RECT* rects)
{
    VkClearValue v;
    memset(&v, 0, sizeof v);
    memcpy(v.color.float32, color, sizeof v.color.float32);
    list_clear(list_of(self), (const dx_desc*)h.ptr, VK_IMAGE_ASPECT_COLOR_BIT, &v, n, rects);
}

static void STDMETHODCALLTYPE list_clear_dsv(ID3D12GraphicsCommandList1* self, D3D12_CPU_DESCRIPTOR_HANDLE h,
        D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil, UINT n, const D3D12_RECT* rects)
{
    const dx_desc* d = (const dx_desc*)h.ptr;
    if (!d || !dx_desc_live(d))
        return;
    VkImageAspectFlags aspects = 0;
    if (flags & D3D12_CLEAR_FLAG_DEPTH)
        aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (flags & D3D12_CLEAR_FLAG_STENCIL)
        aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
    VkClearValue v;
    memset(&v, 0, sizeof v);
    v.depthStencil.depth = list_unit(depth);
    v.depthStencil.stencil = stencil;
    list_clear(list_of(self), d, aspects & d->res->img.format.aspects, &v, n, rects);
}

/* ---- copies --------------------------------------------------------------- */
static void STDMETHODCALLTYPE list_copy_buffer(ID3D12GraphicsCommandList1* self, ID3D12Resource* dst,
        UINT64 dst_off, ID3D12Resource* src, UINT64 src_off, UINT64 n)
{
    dx_list* l = list_of(self);
    const dx_res* d = (const dx_res*)dst;
    const dx_res* s = (const dx_res*)src;
    if (!list_recording(l) || !d || !s || !n)
        return;
    if (!d->is_buffer || !s->is_buffer || n > d->buf.size || dst_off > d->buf.size - n ||
        n > s->buf.size || src_off > s->buf.size - n) {
        DX_NOT_DONE("a buffer copy outside its buffers\n");
        return;
    }
    list_end_rendering(l);
    const VkBufferCopy c = { src_off, dst_off, n };
    dx.vk->fn.vkCmdCopyBuffer(l->cmd, s->buf.handle, d->buf.handle, 1, &c);
    list_transfer_barrier(l);
}

static uint32_t list_least(uint32_t a, uint32_t b) { return a < b ? a : b; }

/* One copy between a placed footprint in a buffer and a texture. */
static void list_copy_footprint(dx_list* l, const D3D12_TEXTURE_COPY_LOCATION* in_buf,
        const D3D12_TEXTURE_COPY_LOCATION* in_tex, UINT x, UINT y, UINT z, const D3D12_BOX* box, int to_buffer)
{
    const dx_res* buf = (const dx_res*)in_buf->pResource;
    const dx_res* tex = (const dx_res*)in_tex->pResource;
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT* f = &in_buf->PlacedFootprint;
    list_sub s;
    if (!buf->is_buffer || tex->is_buffer || list_subresource(tex, in_tex->SubresourceIndex, &s)) {
        DX_NOT_DONE("a texture copy of this kind\n");
        return;
    }
    const uint32_t bw = tex->img.format.block_w, bh = tex->img.format.block_h;
    const uint32_t bytes = rsx_vk_format_copy_bytes(&tex->img.format, s.aspect);
    /* where in the footprint and where in the texture */
    uint32_t bx = 0, by = 0, bz = 0, tx = 0, ty = 0, tz = 0, w, h, d;
    if (to_buffer) {
        bx = x; by = y; bz = z;
        if (box) { tx = box->left; ty = box->top; tz = box->front; }
        w = box ? box->right - box->left : s.w;
        h = box ? box->bottom - box->top : s.h;
        d = box ? box->back - box->front : s.d;
    } else {
        tx = x; ty = y; tz = z;
        if (box) { bx = box->left; by = box->top; bz = box->front; }
        w = box ? box->right - box->left : f->Footprint.Width;
        h = box ? box->bottom - box->top : f->Footprint.Height;
        d = box ? box->back - box->front : f->Footprint.Depth;
    }
    if (tx >= s.w || ty >= s.h || tz >= s.d)
        return;
    w = list_least(w, s.w - tx);
    h = list_least(h, s.h - ty);
    d = list_least(d, s.d - tz);
    if (!w || !h || !d)
        return;
    const uint32_t rows = (f->Footprint.Height + bh - 1u) / bh;
    const VkDeviceSize pitch = f->Footprint.RowPitch;
    const VkDeviceSize off = f->Offset + bz * pitch * rows + (by / bh) * pitch + (VkDeviceSize)(bx / bw) * bytes;
    if (!bytes || pitch % bytes || off % bytes ||
        ((tex->img.format.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) && off % 4u)) {
        DX_NOT_DONE("a texture copy with offset %llu and pitch %llu\n",
                    (unsigned long long)off, (unsigned long long)pitch);
        return;
    }
    const VkBufferImageCopy region = {
        .bufferOffset = off,
        .bufferRowLength = (uint32_t)(pitch / bytes) * bw,
        .bufferImageHeight = rows * bh,
        .imageSubresource = { s.aspect, s.mip, s.layer, 1 },
        .imageOffset = { (int32_t)tx, (int32_t)ty, (int32_t)tz },
        .imageExtent = { w, h, d },
    };
    list_flush_clears(l, tex);
    list_end_rendering(l);
    if (tex->keep_general)
        list_flush_attach_sync(l, LIST_SYNC_COLOR | LIST_SYNC_DEPTH, 1);
    if (to_buffer)
        dx.vk->fn.vkCmdCopyImageToBuffer(l->cmd, tex->img.handle,
            tex->keep_general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            buf->buf.handle, 1, &region);
    else {
        if (!tex->keep_general)
            list_copy_check(l, tex, in_tex->SubresourceIndex);
        dx.vk->fn.vkCmdCopyBufferToImage(l->cmd, buf->buf.handle, tex->img.handle,
            tex->keep_general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1, &region);
    }
    if (to_buffer || tex->keep_general)
        list_transfer_barrier(l);
}

static void list_copy_images(dx_list* l, const D3D12_TEXTURE_COPY_LOCATION* dst,
        const D3D12_TEXTURE_COPY_LOCATION* src, UINT x, UINT y, UINT z, const D3D12_BOX* box)
{
    const dx_res* dr = (const dx_res*)dst->pResource;
    const dx_res* sr = (const dx_res*)src->pResource;
    list_sub d, s;
    if (dr->is_buffer || sr->is_buffer || list_subresource(dr, dst->SubresourceIndex, &d) ||
        list_subresource(sr, src->SubresourceIndex, &s) || d.aspect != s.aspect) {
        DX_NOT_DONE("a copy between textures of different kinds\n");
        return;
    }
    const uint32_t sx = box ? box->left : 0, sy = box ? box->top : 0, sz = box ? box->front : 0;
    if (sx >= s.w || sy >= s.h || sz >= s.d || x >= d.w || y >= d.h || z >= d.d)
        return;
    const uint32_t w = list_least(box ? box->right - box->left : s.w, list_least(s.w - sx, d.w - x));
    const uint32_t h = list_least(box ? box->bottom - box->top : s.h, list_least(s.h - sy, d.h - y));
    const uint32_t n = list_least(box ? box->back - box->front : s.d, list_least(s.d - sz, d.d - z));
    if (!w || !h || !n)
        return;
    const VkImageCopy region = {
        .srcSubresource = { s.aspect, s.mip, s.layer, 1 },
        .srcOffset = { (int32_t)sx, (int32_t)sy, (int32_t)sz },
        .dstSubresource = { d.aspect, d.mip, d.layer, 1 },
        .dstOffset = { (int32_t)x, (int32_t)y, (int32_t)z },
        .extent = { w, h, n },
    };
    list_flush_clears(l, sr);
    list_flush_clears(l, dr);
    list_end_rendering(l);
    if (sr->keep_general || dr->keep_general)
        list_flush_attach_sync(l, LIST_SYNC_COLOR | LIST_SYNC_DEPTH, 1);
    if (!dr->keep_general)
        list_copy_check(l, dr, dst->SubresourceIndex);
    dx.vk->fn.vkCmdCopyImage(l->cmd, sr->img.handle,
        sr->keep_general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        dr->img.handle,
        dr->keep_general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        1, &region);
    if (sr->keep_general || dr->keep_general)
        list_transfer_barrier(l);
}

static void STDMETHODCALLTYPE list_copy_texture(ID3D12GraphicsCommandList1* self,
        const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
        const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box)
{
    dx_list* l = list_of(self);
    if (!list_recording(l) || !dst || !src || !dst->pResource || !src->pResource)
        return;
    const int dst_placed = dst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    const int src_placed = src->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    if (src_placed && !dst_placed)
        list_copy_footprint(l, src, dst, x, y, z, box, 0);
    else if (dst_placed && !src_placed)
        list_copy_footprint(l, dst, src, x, y, z, box, 1);
    else if (!dst_placed)
        list_copy_images(l, dst, src, x, y, z, box);
    else
        DX_NOT_DONE("a copy from a buffer footprint to another\n");
}

static void STDMETHODCALLTYPE list_copy_resource(ID3D12GraphicsCommandList1* self, ID3D12Resource* dst,
                                                 ID3D12Resource* src)
{
    dx_list* l = list_of(self);
    const dx_res* d = (const dx_res*)dst;
    const dx_res* s = (const dx_res*)src;
    if (!list_recording(l) || !d || !s || d->is_buffer != s->is_buffer)
        return;
    if (!d->is_buffer) {
        list_flush_clears(l, s);
        list_flush_clears(l, d);
    }
    list_end_rendering(l);
    if (d->is_buffer) {
        const VkBufferCopy c = { 0, 0, s->buf.size < d->buf.size ? s->buf.size : d->buf.size };
        dx.vk->fn.vkCmdCopyBuffer(l->cmd, s->buf.handle, d->buf.handle, 1, &c);
        list_transfer_barrier(l);
    } else {
        if (d->img.width != s->img.width || d->img.height != s->img.height || d->img.depth != s->img.depth ||
            d->img.mips != s->img.mips || d->img.layers != s->img.layers ||
            d->img.format.aspects != s->img.format.aspects) {
            DX_NOT_DONE("CopyResource between textures of different shapes\n");
            return;
        }
        if (s->keep_general || d->keep_general)
            list_flush_attach_sync(l, LIST_SYNC_COLOR | LIST_SYNC_DEPTH, 1);
        if (!d->keep_general)
            list_copy_check(l, d, UINT32_MAX);
        for (uint32_t m = 0; m < s->img.mips; m++) {
            const VkImageCopy region = {
                .srcSubresource = { s->img.format.aspects, m, 0, s->img.layers },
                .dstSubresource = { d->img.format.aspects, m, 0, d->img.layers },
                .extent = { s->img.width >> m ? s->img.width >> m : 1u,
                            s->img.height >> m ? s->img.height >> m : 1u,
                            s->img.depth >> m ? s->img.depth >> m : 1u },
            };
            dx.vk->fn.vkCmdCopyImage(l->cmd, s->img.handle,
                s->keep_general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                d->img.handle,
                d->keep_general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                1, &region);
        }
        if (s->keep_general || d->keep_general)
            list_transfer_barrier(l);
    }
}

/* ---- queries ----------------------------------------------------------------
 * An occlusion query starts and ends outside rendering, so it may hold several
 * rendering blocks. Every query is reset right before it is used. */
static void STDMETHODCALLTYPE list_query_begin(ID3D12GraphicsCommandList1* self, ID3D12QueryHeap* heap,
                                               D3D12_QUERY_TYPE type, UINT index)
{
    dx_list* l = list_of(self);
    dx_queries* q = (dx_queries*)heap;
    if (!list_recording(l) || !q || index >= q->count)
        return;
    if (q->timestamps || type != D3D12_QUERY_TYPE_OCCLUSION) {
        DX_NOT_DONE("BeginQuery of type %d\n", (int)type);
        return;
    }
    list_end_rendering(l);
    dx.vk->fn.vkCmdResetQueryPool(l->cmd, q->pool, index, 1);
    dx.vk->fn.vkCmdBeginQuery(l->cmd, q->pool, index,
                              dx.vk->has_precise_occlusion ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    q->state[index] = DX_QUERY_OPEN;
}

static void STDMETHODCALLTYPE list_query_end(ID3D12GraphicsCommandList1* self, ID3D12QueryHeap* heap,
                                             D3D12_QUERY_TYPE type, UINT index)
{
    dx_list* l = list_of(self);
    dx_queries* q = (dx_queries*)heap;
    if (!list_recording(l) || !q || index >= q->count)
        return;
    if (q->timestamps ? type != D3D12_QUERY_TYPE_TIMESTAMP : type != D3D12_QUERY_TYPE_OCCLUSION) {
        DX_NOT_DONE("EndQuery of type %d\n", (int)type);
        return;
    }
    if (!q->timestamps && q->state[index] != DX_QUERY_OPEN)
        return;   /* its BeginQuery was never recorded */
    q->state[index] = DX_QUERY_ENDED;
    if (q->timestamps)
        list_flush_clears(l, NULL);
    list_end_rendering(l);
    if (q->timestamps) {
        dx.vk->fn.vkCmdResetQueryPool(l->cmd, q->pool, index, 1);
        dx.vk->fn.vkCmdWriteTimestamp2(l->cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, index);
    } else {
        dx.vk->fn.vkCmdEndQuery(l->cmd, q->pool, index);
    }
}

static void STDMETHODCALLTYPE list_query_resolve(ID3D12GraphicsCommandList1* self, ID3D12QueryHeap* heap,
        D3D12_QUERY_TYPE type, UINT start, UINT count, ID3D12Resource* dst, UINT64 offset)
{
    dx_list* l = list_of(self);
    const dx_queries* q = (const dx_queries*)heap;
    const dx_res* d = (const dx_res*)dst;
    (void)type;
    if (!list_recording(l) || !q || !d || !count)
        return;
    const VkDeviceSize bytes = (VkDeviceSize)count * 8u;
    if (!d->is_buffer || start >= q->count || count > q->count - start || offset % 8u ||
        bytes > d->buf.size || offset > d->buf.size - bytes) {
        DX_NOT_DONE("ResolveQueryData outside its heap or buffer\n");
        return;
    }
    list_end_rendering(l);
    /* The copy waits for each result, so a query that never ran would hang the
     * graphics card: those read as 0. A query still open here is fine: the
     * renderer's parked lists end it, and they are submitted before this one. */
    for (UINT i = 0, n; i < count; i += n) {
        const int ran = q->state[start + i] != DX_QUERY_NEVER;
        const VkDeviceSize at = offset + (VkDeviceSize)i * 8u;
        for (n = 1; i + n < count && (q->state[start + i + n] != DX_QUERY_NEVER) == ran; n++)
            ;
        if (ran)
            dx.vk->fn.vkCmdCopyQueryPoolResults(l->cmd, q->pool, start + i, n, d->buf.handle, at, 8,
                                                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        else
            dx.vk->fn.vkCmdFillBuffer(l->cmd, d->buf.handle, at, (VkDeviceSize)n * 8u, 0);
    }
}

/* ---- creation and submission ---------------------------------------------- */
HRESULT dx_list_create(dx_alloc* a, dx_pso* pso, ID3D12GraphicsCommandList** out)
{
    *out = NULL;
    if (!a)
        return E_INVALIDARG;
    dx_list* l = (dx_list*)calloc(1, sizeof *l);
    if (!l)
        return E_OUTOFMEMORY;
    l->lpVtbl = &s_list_vt;
    l->ref = 1;
    const HRESULT hr = list_start(l, a, pso);   /* a new list is open */
    if (FAILED(hr)) {
        free(l);
        return hr;
    }
    *out = (ID3D12GraphicsCommandList*)l;
    return S_OK;
}

VkCommandBuffer dx_list_close_for_submit(ID3D12CommandList* list)
{
    const dx_list* l = (const dx_list*)list;
    if (!l || l->lpVtbl != &s_list_vt)
        return VK_NULL_HANDLE;
    if (l->open) {
        DX_NOT_DONE("a command list was submitted while still open\n");
        return VK_NULL_HANDLE;
    }
    return l->cmd;
}

static void STDMETHODCALLTYPE queue_execute(ID3D12CommandQueue* self, UINT n, ID3D12CommandList* const* lists)
{
    (void)self;
    VkCommandBuffer cmds[DX_LIST_BATCH];
    uint32_t m = 0;
    for (UINT i = 0; lists && i < n; i++) {
        const VkCommandBuffer c = dx_list_close_for_submit(lists[i]);
        if (!c)
            continue;
        cmds[m++] = c;
        if (m == DX_LIST_BATCH) {
            dx_submit(m, cmds);   /* says why when it fails */
            m = 0;
        }
    }
    if (m)
        dx_submit(m, cmds);
}

static HRESULT STDMETHODCALLTYPE dev_list(ID3D12Device* self, UINT node, D3D12_COMMAND_LIST_TYPE type,
        ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso, REFIID riid, void** out)
{
    (void)self; (void)node; (void)type; (void)riid;
    return dx_list_create((dx_alloc*)alloc, (dx_pso*)pso, (ID3D12GraphicsCommandList**)out);
}

void dx_list_methods(ID3D12DeviceVtbl* device, ID3D12CommandQueueVtbl* queue)
{
    device->CreateCommandList = dev_list;
    queue->ExecuteCommandLists = queue_execute;

    ID3D12GraphicsCommandList1Vtbl* v = &s_list_vt;
    memset(v, 0, sizeof *v);
    v->QueryInterface = list_query;
    v->AddRef = list_addref;
    v->Release = list_release;
    v->SetName = list_set_name;
    v->GetType = list_type;
    v->Close = list_close;
    v->Reset = list_reset;
    v->DrawInstanced = list_draw;
    v->DrawIndexedInstanced = list_draw_indexed;
    v->Dispatch = list_dispatch;
    v->CopyBufferRegion = list_copy_buffer;
    v->CopyTextureRegion = list_copy_texture;
    v->CopyResource = list_copy_resource;
    v->IASetPrimitiveTopology = list_topology;
    v->RSSetViewports = list_viewports;
    v->RSSetScissorRects = list_scissors;
    v->OMSetBlendFactor = list_blend_factor;
    v->OMSetStencilRef = list_stencil_ref;
    v->SetPipelineState = list_set_pso;
    v->ResourceBarrier = list_resource_barrier;
    v->SetDescriptorHeaps = list_set_heaps;
    v->SetComputeRootSignature = list_cs_root;
    v->SetGraphicsRootSignature = list_gfx_root;
    v->SetComputeRootDescriptorTable = list_cs_table;
    v->SetGraphicsRootDescriptorTable = list_gfx_table;
    v->SetComputeRoot32BitConstant = list_cs_constant;
    v->SetGraphicsRoot32BitConstant = list_gfx_constant;
    v->SetComputeRoot32BitConstants = list_cs_constants;
    v->SetGraphicsRoot32BitConstants = list_gfx_constants;
    v->SetComputeRootConstantBufferView = list_cs_view;
    v->SetGraphicsRootConstantBufferView = list_gfx_view;
    v->SetComputeRootShaderResourceView = list_cs_view;
    v->SetGraphicsRootShaderResourceView = list_gfx_view;
    v->SetComputeRootUnorderedAccessView = list_cs_view;
    v->SetGraphicsRootUnorderedAccessView = list_gfx_view;
    v->IASetIndexBuffer = list_index_buffer;
    v->IASetVertexBuffers = list_vertex_buffers;
    v->OMSetRenderTargets = list_targets_set;
    v->ClearDepthStencilView = list_clear_dsv;
    v->ClearRenderTargetView = list_clear_rtv;
    v->OMSetDepthBounds = list_depth_bounds;
    v->BeginQuery = list_query_begin;
    v->EndQuery = list_query_end;
    v->ResolveQueryData = list_query_resolve;
    /* predication, bundles, markers: each says "not done" once */
    dx_fill_missing(v, sizeof *v, "ID3D12GraphicsCommandList");
}
