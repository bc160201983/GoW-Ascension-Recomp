/*
 * ps3recomp - Vulkan stand-ins for DirectX 12: device, queue, fences,
 * allocators, descriptor heaps and swap chain. See rsx_vk_dx_int.h.
 *
 * Methods nobody wrote yet are filled by dx_fill_missing: they say so once and
 * return E_NOTIMPL. Command lists are in rsx_vk_dx_list.c.
 */
#include "rsx_vk_dx_int.h"

dx_globals dx;

/* ---- methods nobody wrote yet ------------------------------------------- */
#define DX_STUB_SLOTS 80u
static struct { const void* vtbl; const char* name; volatile LONG said[3]; } s_missing[16];

static void dx_say_missing(void* self, unsigned slot)
{
    const void* vtbl = *(const void* const*)self;
    for (unsigned i = 0; i < 16u; i++) {
        if (s_missing[i].vtbl != vtbl)
            continue;
        const LONG bit = (LONG)(1u << (slot % 32u));
        if (!(InterlockedOr(&s_missing[i].said[slot / 32u], bit) & bit)) {
            DX_LOG("not done: %s method %u\n", s_missing[i].name, slot);
            fflush(stderr);
        }
        return;
    }
}

#define DX_STUB(t, u) static HRESULT STDMETHODCALLTYPE dx_stub_##t##_##u(void* self) \
    { dx_say_missing(self, t * 10u + u); return E_NOTIMPL; }
#define DX_ENTRY(t, u) (void*)dx_stub_##t##_##u,
#define DX_TEN(X, t) X(t,0) X(t,1) X(t,2) X(t,3) X(t,4) X(t,5) X(t,6) X(t,7) X(t,8) X(t,9)
DX_TEN(DX_STUB, 0) DX_TEN(DX_STUB, 1) DX_TEN(DX_STUB, 2) DX_TEN(DX_STUB, 3)
DX_TEN(DX_STUB, 4) DX_TEN(DX_STUB, 5) DX_TEN(DX_STUB, 6) DX_TEN(DX_STUB, 7)
static void* const s_stubs[DX_STUB_SLOTS] = {
    DX_TEN(DX_ENTRY, 0) DX_TEN(DX_ENTRY, 1) DX_TEN(DX_ENTRY, 2) DX_TEN(DX_ENTRY, 3)
    DX_TEN(DX_ENTRY, 4) DX_TEN(DX_ENTRY, 5) DX_TEN(DX_ENTRY, 6) DX_TEN(DX_ENTRY, 7)
};

void dx_fill_missing(void* vtbl, size_t bytes, const char* what)
{
    void** v = (void**)vtbl;
    for (unsigned i = 0; i < 16u; i++)
        if (!s_missing[i].vtbl || s_missing[i].vtbl == vtbl) {
            s_missing[i].name = what;
            s_missing[i].vtbl = vtbl;
            break;
        }
    for (size_t i = 0; i < bytes / sizeof *v && i < DX_STUB_SLOTS; i++)
        if (!v[i])
            v[i] = s_stubs[i];
}

/* ---- shared IUnknown ----------------------------------------------------- */
typedef struct dx_obj { void* lpVtbl; volatile LONG ref; } dx_obj;

static ULONG STDMETHODCALLTYPE obj_addref(void* self)
{
    return (ULONG)InterlockedIncrement(&((dx_obj*)self)->ref);
}
/* The device, queue and swap chain live until dx_shutdown. */
static ULONG STDMETHODCALLTYPE obj_release_static(void* self)
{
    return (ULONG)InterlockedDecrement(&((dx_obj*)self)->ref);
}
static HRESULT STDMETHODCALLTYPE obj_query(void* self, REFIID riid, void** out)
{
    if (!out)
        return E_POINTER;
    if (!IsEqualGUID(riid, &IID_IUnknown)) {
        *out = NULL;
        return E_NOINTERFACE;
    }
    obj_addref(self);
    *out = self;
    return S_OK;
}
/* Debug names are not used. */
static HRESULT STDMETHODCALLTYPE obj_set_name(void* self, LPCWSTR name)
{
    (void)self; (void)name;
    return S_OK;
}

/* ---- the timeline -------------------------------------------------------- */
static void dx_lost(const char* what, VkResult r)
{
    if (!InterlockedExchange(&dx.dead, 1)) {
        InterlockedExchange(&dx.lost, 1);
        DX_LOG("%s failed: %s (VkResult %d)\n", what,
               r == VK_ERROR_DEVICE_LOST ? "VK_ERROR_DEVICE_LOST" : "VK_ERROR_(other)", (int)r);
        fflush(stderr);
    }
}

static uint64_t dx_reached(void)
{
    uint64_t v = 0;
    const VkResult r = dx.vk->fn.vkGetSemaphoreCounterValue(dx.vk->device, dx.timeline, &v);
    if (r != VK_SUCCESS)
        dx_lost("vkGetSemaphoreCounterValue", r);
    return v;
}

static void dx_wait(uint64_t value, uint64_t timeout_ns)
{
    VkSemaphoreWaitInfo wi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1,
        .pSemaphores = &dx.timeline,
        .pValues = &value,
    };
    const VkResult r = dx.vk->fn.vkWaitSemaphores(dx.vk->device, &wi, timeout_ns);
    if (r != VK_SUCCESS && r != VK_TIMEOUT)
        dx_lost("vkWaitSemaphores", r);
}

/* ---- fences --------------------------------------------------------------
 * A queue Signal is remembered with the number of the last submit before it.
 * One thread sets the events of waiters when the graphics card gets there. */
typedef struct dx_fence {
    ID3D12FenceVtbl* lpVtbl;
    volatile LONG    ref;
    UINT64           completed;
} dx_fence;
typedef struct dx_signal {
    struct dx_signal* next;
    dx_fence*         fence;
    uint64_t          at;
    UINT64            value;
} dx_signal;
typedef struct dx_waiter {
    struct dx_waiter* next;
    dx_fence*         fence;
    UINT64            value;
    HANDLE            event;
} dx_waiter;

static SRWLOCK       s_fence_lock;
static dx_signal*    s_signals;
static dx_signal*    s_signal_free;
static dx_waiter*    s_waiters;
static dx_waiter*    s_waiter_free;
static HANDLE        s_wake, s_thread;
static volatile LONG s_quit;
static ID3D12FenceVtbl s_fence_vt;

/* s_fence_lock is held. */
static void fence_pump(void)
{
    const uint64_t done = dx.dead ? UINT64_MAX : dx_reached();
    while (s_signals && s_signals->at <= done) {
        dx_signal* s = s_signals;
        s_signals = s->next;
        s->fence->completed = s->value;
        s->next = s_signal_free;
        s_signal_free = s;
    }
    for (dx_waiter** p = &s_waiters; *p;) {
        dx_waiter* w = *p;
        if (w->fence->completed >= w->value) {
            SetEvent(w->event);
            *p = w->next;
            w->next = s_waiter_free;
            s_waiter_free = w;
        } else {
            p = &w->next;
        }
    }
}

static DWORD WINAPI fence_thread(LPVOID unused)
{
    (void)unused;
    while (!s_quit) {
        uint64_t at = UINT64_MAX;
        AcquireSRWLockExclusive(&s_fence_lock);
        fence_pump();
        for (const dx_waiter* w = s_waiters; w; w = w->next)
            for (const dx_signal* s = s_signals; s; s = s->next)
                if (s->fence == w->fence && s->value >= w->value) {
                    if (s->at < at)
                        at = s->at;
                    break;
                }
        ReleaseSRWLockExclusive(&s_fence_lock);
        if (at != UINT64_MAX)
            dx_wait(at, 10000000ull);
        else
            WaitForSingleObject(s_wake, INFINITE);
    }
    return 0;
}

static UINT64 STDMETHODCALLTYPE fence_completed(ID3D12Fence* self)
{
    AcquireSRWLockExclusive(&s_fence_lock);
    fence_pump();
    const UINT64 v = ((dx_fence*)self)->completed;
    ReleaseSRWLockExclusive(&s_fence_lock);
    return v;
}

static HRESULT STDMETHODCALLTYPE fence_on_completion(ID3D12Fence* self, UINT64 value, HANDLE event)
{
    dx_fence* f = (dx_fence*)self;
    if (!event) {   /* DirectX 12: wait directly on the timeline semaphore */
        for (;;) {
            uint64_t at = 0;
            AcquireSRWLockExclusive(&s_fence_lock);
            fence_pump();
            if (f->completed >= value || dx.dead) {
                ReleaseSRWLockExclusive(&s_fence_lock);
                return S_OK;
            }
            for (const dx_signal* s = s_signals; s; s = s->next)
                if (s->fence == f && s->value >= value) { at = s->at; break; }
            ReleaseSRWLockExclusive(&s_fence_lock);
            if (at)
                dx_wait(at, 10000000ull);
            else
                Sleep(1);
        }
    }
    HRESULT hr = S_OK;
    AcquireSRWLockExclusive(&s_fence_lock);
    fence_pump();
    if (f->completed >= value) {
        SetEvent(event);
    } else {
        dx_waiter* w = s_waiter_free;
        if (w)
            s_waiter_free = w->next;
        else
            w = (dx_waiter*)malloc(sizeof *w);
        if (w) {
            w->fence = f;
            w->value = value;
            w->event = event;
            w->next = s_waiters;
            s_waiters = w;
        } else {
            hr = E_OUTOFMEMORY;
        }
    }
    ReleaseSRWLockExclusive(&s_fence_lock);
    SetEvent(s_wake);
    return hr;
}

static HRESULT STDMETHODCALLTYPE fence_signal(ID3D12Fence* self, UINT64 value)
{
    AcquireSRWLockExclusive(&s_fence_lock);
    ((dx_fence*)self)->completed = value;
    fence_pump();
    ReleaseSRWLockExclusive(&s_fence_lock);
    SetEvent(s_wake);
    return S_OK;
}

static ULONG STDMETHODCALLTYPE fence_release(ID3D12Fence* self)
{
    dx_fence* f = (dx_fence*)self;
    const LONG n = InterlockedDecrement(&f->ref);
    if (n)
        return (ULONG)n;
    AcquireSRWLockExclusive(&s_fence_lock);
    for (dx_signal** p = &s_signals; *p;) {
        dx_signal* s = *p;
        if (s->fence == f) { *p = s->next; s->next = s_signal_free; s_signal_free = s; }
        else p = &s->next;
    }
    for (dx_waiter** p = &s_waiters; *p;) {
        dx_waiter* w = *p;
        if (w->fence == f) { *p = w->next; w->next = s_waiter_free; s_waiter_free = w; }
        else p = &w->next;
    }
    ReleaseSRWLockExclusive(&s_fence_lock);
    free(f);
    return 0;
}

/* ---- submits -------------------------------------------------------------
 * Command buffers of our own: the first layout and zeroing of new resources. */
#define DX_OWN 8u
static struct { VkCommandPool pool; VkCommandBuffer cmd; uint64_t at; } s_own[DX_OWN];
static uint32_t s_own_next;

/* queue_lock is held. */
static VkCommandBuffer own_begin(void)
{
    const uint32_t i = s_own_next++ % DX_OWN;
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (s_own[i].at)
        dx_wait(s_own[i].at, UINT64_MAX);
    VkResult r = dx.vk->fn.vkResetCommandPool(dx.vk->device, s_own[i].pool, 0);
    if (r == VK_SUCCESS)
        r = dx.vk->fn.vkBeginCommandBuffer(s_own[i].cmd, &bi);
    if (r != VK_SUCCESS) {
        dx_lost("vkBeginCommandBuffer", r);
        return VK_NULL_HANDLE;
    }
    s_own[i].at = (uint64_t)dx.submitted + 1u;
    return s_own[i].cmd;
}

#define DX_MAX_SUBMIT 32u

/* queue_lock is held. */
static int submit_locked(uint32_t n, const VkCommandBuffer* cmds)
{
    VkCommandBufferSubmitInfo info[DX_MAX_SUBMIT + 1u];
    uint32_t count = 0;
    if (dx.dead)
        return 0;
    if (n > DX_MAX_SUBMIT) {
        DX_NOT_DONE("more than %u command lists in one submit\n", DX_MAX_SUBMIT);
        return -1;
    }
    memset(info, 0, sizeof info);
    if (dx_res_has_new()) {
        VkCommandBuffer init = own_begin();
        if (!init)
            return -1;
        dx_res_record_new(init);
        const VkResult r = dx.vk->fn.vkEndCommandBuffer(init);
        if (r != VK_SUCCESS) {
            dx_lost("vkEndCommandBuffer", r);
            return -1;
        }
        info[count].sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        info[count++].commandBuffer = init;
    }
    for (uint32_t i = 0; i < n; i++) {
        info[count].sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        info[count++].commandBuffer = cmds[i];
    }
    dx_res_flush_uploads();
    VkSemaphoreSubmitInfo signal = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = dx.timeline,
        .value = (uint64_t)dx.submitted + 1u,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkSubmitInfo2 submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .commandBufferInfoCount = count,
        .pCommandBufferInfos = info,
        .signalSemaphoreInfoCount = 1,
        .pSignalSemaphoreInfos = &signal,
    };
    const VkResult r = dx.vk->fn.vkQueueSubmit2(dx.vk->queue, 1, &submit, VK_NULL_HANDLE);
    if (r != VK_SUCCESS) {
        dx_lost("vkQueueSubmit2", r);
        return -1;
    }
    InterlockedIncrement64(&dx.submitted);
    dx.stat_submits++;
    return 0;
}

int dx_submit(uint32_t n, const VkCommandBuffer* cmds)
{
    AcquireSRWLockExclusive(&dx.queue_lock);
    const int rc = submit_locked(n, cmds);
    ReleaseSRWLockExclusive(&dx.queue_lock);
    dx_res_collect(dx_reached());
    return rc;
}

/* ---- queue --------------------------------------------------------------- */
static struct { ID3D12CommandQueueVtbl* lpVtbl; volatile LONG ref; } s_queue;
static ID3D12CommandQueueVtbl s_queue_vt;

static HRESULT STDMETHODCALLTYPE queue_signal(ID3D12CommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    (void)self;
    AcquireSRWLockExclusive(&s_fence_lock);
    dx_signal* s = s_signal_free;
    if (s)
        s_signal_free = s->next;
    else
        s = (dx_signal*)malloc(sizeof *s);
    if (!s) {
        ReleaseSRWLockExclusive(&s_fence_lock);
        return E_OUTOFMEMORY;
    }
    s->next = NULL;
    s->fence = (dx_fence*)fence;
    s->value = value;
    s->at = (uint64_t)dx.submitted;
    dx_signal** p = &s_signals;
    while (*p)
        p = &(*p)->next;
    *p = s;
    fence_pump();
    ReleaseSRWLockExclusive(&s_fence_lock);
    SetEvent(s_wake);
    return S_OK;
}

/* ---- command allocators -------------------------------------------------- */
static ID3D12CommandAllocatorVtbl s_alloc_vt;
#define DX_CONST_FIRST ((VkDeviceSize)64 << 10)
#define DX_CONST_CHUNK ((VkDeviceSize)1 << 20)

static HRESULT STDMETHODCALLTYPE alloc_reset(ID3D12CommandAllocator* self)
{
    dx_alloc* a = (dx_alloc*)self;
    if (dx.vk->fn.vkResetCommandPool(dx.vk->device, a->pool, 0) != VK_SUCCESS)
        return E_FAIL;
    for (uint32_t i = 0; i < a->n_sets; i++)
        if (dx.vk->fn.vkResetDescriptorPool(dx.vk->device, a->sets[i], 0) != VK_SUCCESS)
            return E_FAIL;
    a->used = 0;
    a->set_at = 0;
    a->constant_at = 0;
    a->constant_used = 0;
    dx_set_cache_reset(a);
    return S_OK;
}

static ULONG STDMETHODCALLTYPE alloc_release(ID3D12CommandAllocator* self)
{
    dx_alloc* a = (dx_alloc*)self;
    const LONG n = InterlockedDecrement(&a->ref);
    if (n)
        return (ULONG)n;
    dx_set_cache_free(a);
    for (uint32_t i = 0; i < a->n_sets; i++)
        dx.vk->fn.vkDestroyDescriptorPool(dx.vk->device, a->sets[i], NULL);
    for (uint32_t i = 0; i < a->n_constants; i++)
        rsx_vk_buffer_free(dx.mem, &a->constants[i]);
    if (a->pool)
        dx.vk->fn.vkDestroyCommandPool(dx.vk->device, a->pool, NULL);
    free(a->cmds);
    free(a);
    return 0;
}

VkCommandBuffer dx_alloc_cmd(dx_alloc* a)
{
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    if (a->used == a->n_cmds) {
        if (a->n_cmds == a->cap_cmds) {
            const uint32_t cap = a->cap_cmds ? a->cap_cmds * 2u : 4u;
            VkCommandBuffer* more = (VkCommandBuffer*)realloc(a->cmds, cap * sizeof *more);
            if (!more)
                return VK_NULL_HANDLE;
            a->cmds = more;
            a->cap_cmds = cap;
        }
        VkCommandBufferAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = a->pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        if (dx.vk->fn.vkAllocateCommandBuffers(dx.vk->device, &ai, &a->cmds[a->n_cmds]) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        a->n_cmds++;
    }
    VkCommandBuffer cmd = a->cmds[a->used];
    if (dx.vk->fn.vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    a->used++;
    return cmd;
}

int dx_alloc_set(dx_alloc* a, VkDescriptorSetLayout layout, VkDescriptorSet* out)
{
    static const VkDescriptorPoolSize sizes_first[] = {   /* one draw parked in a list of its own: 48 images, 16 samplers */
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 64 },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 64 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 16 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 16 },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 16 },
    };
    static const VkDescriptorPoolSize sizes_small[] = {
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024 },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 1024 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 256 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 256 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 128 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 128 },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 32 },
    };
    static const VkDescriptorPoolSize sizes_large[] = {
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16384 },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 16384 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4096 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4096 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2048 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 2048 },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 512 },
    };
    for (;;) {
        if (a->set_at == a->n_sets) {
            const uint32_t step = a->n_sets < 2u ? a->n_sets : 2u;
            VkDescriptorPoolCreateInfo pi = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                .maxSets = step == 0 ? 8u : step == 1u ? 64u : 1024u,
                .poolSizeCount = (uint32_t)(sizeof sizes_large / sizeof *sizes_large),
                .pPoolSizes = step == 0 ? sizes_first : step == 1u ? sizes_small : sizes_large,
            };
            if (a->n_sets == DX_POOLS ||
                dx.vk->fn.vkCreateDescriptorPool(dx.vk->device, &pi, NULL, &a->sets[a->n_sets]) != VK_SUCCESS) {
                DX_LOG("no more descriptor pools (%u in use)\n", a->n_sets);
                return -1;
            }
            a->n_sets++;
        }
        VkDescriptorSetAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = a->sets[a->set_at],
            .descriptorSetCount = 1,
            .pSetLayouts = &layout,
        };
        const VkResult r = dx.vk->fn.vkAllocateDescriptorSets(dx.vk->device, &ai, out);
        if (r == VK_SUCCESS)
            return 0;
        if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) {
            DX_LOG("vkAllocateDescriptorSets failed (VkResult %d)\n", (int)r);
            return -1;
        }
        a->set_at++;
    }
}

int dx_alloc_constants(dx_alloc* a, const void* data, VkDeviceSize size, VkBuffer* buf, VkDeviceSize* off)
{
    VkDeviceSize align = dx.vk->props.limits.minUniformBufferOffsetAlignment;
    if (!align)
        align = 1;
    if (!size || size > DX_CONST_CHUNK)
        return -1;
    for (;;) {
        if (a->constant_at >= a->n_constants) {
            const VkDeviceSize chunk = (a->n_constants == 0 && size <= DX_CONST_FIRST)
                                     ? DX_CONST_FIRST : DX_CONST_CHUNK;
            if (a->n_constants == DX_CHUNKS ||
                rsx_vk_buffer_make(dx.mem, chunk, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                   RSX_VK_MEM_UPLOAD, &a->constants[a->n_constants]))
                return -1;
            a->n_constants++;
            a->constant_used = 0;
        }
        const VkDeviceSize at = (a->constant_used + align - 1) / align * align;
        if (at + size <= a->constants[a->constant_at].size) {
            if (rsx_vk_buffer_write(dx.mem, &a->constants[a->constant_at], at, data, size))
                return -1;
            *buf = a->constants[a->constant_at].handle;
            *off = at;
            a->constant_used = at + size;
            return 0;
        }
        a->constant_at++;
        a->constant_used = 0;
    }
}

/* ---- descriptor heaps ---------------------------------------------------- */
static ID3D12DescriptorHeapVtbl s_heap_vt;

static D3D12_DESCRIPTOR_HEAP_DESC* STDMETHODCALLTYPE heap_desc(ID3D12DescriptorHeap* self,
                                                               D3D12_DESCRIPTOR_HEAP_DESC* ret)
{
    *ret = ((dx_heap*)self)->desc;
    return ret;
}
static D3D12_CPU_DESCRIPTOR_HANDLE* STDMETHODCALLTYPE heap_cpu(ID3D12DescriptorHeap* self,
                                                               D3D12_CPU_DESCRIPTOR_HANDLE* ret)
{
    ret->ptr = (SIZE_T)((dx_heap*)self)->slots;
    return ret;
}
static D3D12_GPU_DESCRIPTOR_HANDLE* STDMETHODCALLTYPE heap_gpu(ID3D12DescriptorHeap* self,
                                                               D3D12_GPU_DESCRIPTOR_HANDLE* ret)
{
    ret->ptr = (UINT64)(uintptr_t)((dx_heap*)self)->slots;
    return ret;
}
static ULONG STDMETHODCALLTYPE heap_release(ID3D12DescriptorHeap* self)
{
    dx_heap* h = (dx_heap*)self;
    const LONG n = InterlockedDecrement(&h->ref);
    if (n)
        return (ULONG)n;
    free(h->slots);
    free(h);
    return 0;
}

/* ---- query heaps --------------------------------------------------------- */
static ID3D12QueryHeapVtbl s_query_vt;

static ULONG STDMETHODCALLTYPE query_release(ID3D12QueryHeap* self)
{
    dx_queries* q = (dx_queries*)self;
    const LONG n = InterlockedDecrement(&q->ref);
    if (n)
        return (ULONG)n;
    dx_wait((uint64_t)dx.submitted, UINT64_MAX);   /* submitted lists may use it */
    dx.vk->fn.vkDestroyQueryPool(dx.vk->device, q->pool, NULL);
    free(q);
    return 0;
}

static HRESULT STDMETHODCALLTYPE dev_query_heap(ID3D12Device* self, const D3D12_QUERY_HEAP_DESC* d,
                                                REFIID riid, void** out)
{
    (void)self; (void)riid;
    *out = NULL;
    const int timestamps = d->Type == D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    if (!timestamps && d->Type != D3D12_QUERY_HEAP_TYPE_OCCLUSION) {
        DX_NOT_DONE("query heaps of type %d\n", (int)d->Type);
        return E_NOTIMPL;
    }
    VkQueryPoolCreateInfo qi = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = timestamps ? VK_QUERY_TYPE_TIMESTAMP : VK_QUERY_TYPE_OCCLUSION,
        .queryCount = d->Count,
    };
    dx_queries* q = (dx_queries*)calloc(1, sizeof *q + d->Count);
    if (!q)
        return E_OUTOFMEMORY;
    const VkResult r = dx.vk->fn.vkCreateQueryPool(dx.vk->device, &qi, NULL, &q->pool);
    if (r != VK_SUCCESS) {
        DX_LOG("vkCreateQueryPool failed (VkResult %d)\n", (int)r);
        free(q);
        return E_FAIL;
    }
    q->lpVtbl = &s_query_vt;
    q->ref = 1;
    q->count = d->Count;
    q->timestamps = timestamps;
    *out = q;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE queue_frequency(ID3D12CommandQueue* self, UINT64* hz)
{
    (void)self;
    const double ns = dx.vk->props.limits.timestampPeriod;
    if (!hz || !(ns > 0.0))
        return E_FAIL;
    *hz = (UINT64)(1e9 / ns + 0.5);
    return S_OK;
}

/* ---- device -------------------------------------------------------------- */
static struct { ID3D12DeviceVtbl* lpVtbl; volatile LONG ref; } s_device;
static ID3D12DeviceVtbl s_device_vt;

static HRESULT STDMETHODCALLTYPE dev_query(ID3D12Device* self, REFIID riid, void** out)
{
    if (!out)
        return E_POINTER;
    if (!IsEqualGUID(riid, &IID_IUnknown) && !IsEqualGUID(riid, &IID_ID3D12Object) &&
        !IsEqualGUID(riid, &IID_ID3D12Device)) {
        *out = NULL;
        return E_NOINTERFACE;
    }
    obj_addref(self);
    *out = self;
    return S_OK;
}

static UINT STDMETHODCALLTYPE dev_node_count(ID3D12Device* self) { (void)self; return 1; }

static HRESULT STDMETHODCALLTYPE dev_queue(ID3D12Device* self, const D3D12_COMMAND_QUEUE_DESC* d,
                                           REFIID riid, void** out)
{
    (void)self; (void)d; (void)riid;
    obj_addref(&s_queue);
    *out = &s_queue;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dev_allocator(ID3D12Device* self, D3D12_COMMAND_LIST_TYPE type,
                                               REFIID riid, void** out)
{
    (void)self; (void)type; (void)riid;
    VkCommandPoolCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = dx.vk->queue_family,
    };
    dx_alloc* a = (dx_alloc*)calloc(1, sizeof *a);
    *out = NULL;
    if (!a)
        return E_OUTOFMEMORY;
    a->lpVtbl = &s_alloc_vt;
    a->ref = 1;
    if (dx.vk->fn.vkCreateCommandPool(dx.vk->device, &pi, NULL, &a->pool) != VK_SUCCESS) {
        free(a);
        return E_FAIL;
    }
    *out = a;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dev_heap(ID3D12Device* self, const D3D12_DESCRIPTOR_HEAP_DESC* d,
                                          REFIID riid, void** out)
{
    (void)self; (void)riid;
    dx_heap* h = (dx_heap*)calloc(1, sizeof *h);
    *out = NULL;
    if (!h)
        return E_OUTOFMEMORY;
    h->lpVtbl = &s_heap_vt;
    h->ref = 1;
    h->desc = *d;
    h->slots = (dx_desc*)calloc(d->NumDescriptors ? d->NumDescriptors : 1u, sizeof *h->slots);
    if (!h->slots) {
        free(h);
        return E_OUTOFMEMORY;
    }
    *out = h;
    return S_OK;
}

static UINT STDMETHODCALLTYPE dev_increment(ID3D12Device* self, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    (void)self; (void)type;
    return (UINT)sizeof(dx_desc);
}

static HRESULT STDMETHODCALLTYPE dev_feature(ID3D12Device* self, D3D12_FEATURE feature, void* data, UINT size)
{
    (void)self;
    if (feature == D3D12_FEATURE_D3D12_OPTIONS2 && data && size == sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS2)) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS2* o = (D3D12_FEATURE_DATA_D3D12_OPTIONS2*)data;
        memset(o, 0, sizeof *o);
        o->DepthBoundsTestSupported = dx.vk->has_depth_bounds;
        return S_OK;
    }
    if (feature == D3D12_FEATURE_D3D12_OPTIONS13 && data && size == sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS13)) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS13* o = (D3D12_FEATURE_DATA_D3D12_OPTIONS13*)data;
        memset(o, 0, sizeof *o);
        o->AlphaBlendFactorSupported = TRUE;   /* VK_BLEND_FACTOR_CONSTANT_ALPHA is always there */
        return S_OK;
    }
    return E_INVALIDARG;   /* the renderer takes this as "not there" */
}

static HRESULT STDMETHODCALLTYPE dev_fence(ID3D12Device* self, UINT64 value, D3D12_FENCE_FLAGS flags,
                                           REFIID riid, void** out)
{
    (void)self; (void)flags; (void)riid;
    dx_fence* f = (dx_fence*)calloc(1, sizeof *f);
    *out = f;
    if (!f)
        return E_OUTOFMEMORY;
    f->lpVtbl = &s_fence_vt;
    f->ref = 1;
    f->completed = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dev_resource(ID3D12Device* self, const D3D12_HEAP_PROPERTIES* hp,
        D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES state,
        const D3D12_CLEAR_VALUE* clear, REFIID riid, void** out)
{
    (void)self; (void)flags; (void)clear; (void)riid;
    dx_res* r = NULL;
    const HRESULT hr = dx_res_create(hp, rd, state, &r);
    if (out)
        *out = r;
    return hr;
}

/* "Cannot be placed": the renderer then makes a committed resource. Our memory
 * allocator already puts many of them into one block. */
static D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE dev_alloc_info(ID3D12Device* self,
        D3D12_RESOURCE_ALLOCATION_INFO* ret, UINT mask, UINT n, const D3D12_RESOURCE_DESC* rd)
{
    (void)self; (void)mask; (void)n; (void)rd;
    ret->SizeInBytes = UINT64_MAX;
    ret->Alignment = 0;
    return ret;
}

static void STDMETHODCALLTYPE dev_srv(ID3D12Device* self, ID3D12Resource* r,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    (void)self;
    dx_view_srv(r, d, (dx_desc*)h.ptr);
}
static void STDMETHODCALLTYPE dev_uav(ID3D12Device* self, ID3D12Resource* r, ID3D12Resource* counter,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    (void)self;
    if (counter)
        DX_NOT_DONE("UAV counters\n");
    dx_view_uav(r, d, (dx_desc*)h.ptr);
}
static void STDMETHODCALLTYPE dev_rtv(ID3D12Device* self, ID3D12Resource* r,
        const D3D12_RENDER_TARGET_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    (void)self;
    dx_view_rtv(r, d, (dx_desc*)h.ptr);
}
static void STDMETHODCALLTYPE dev_dsv(ID3D12Device* self, ID3D12Resource* r,
        const D3D12_DEPTH_STENCIL_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    (void)self;
    dx_view_dsv(r, d, (dx_desc*)h.ptr);
}
static void STDMETHODCALLTYPE dev_sampler(ID3D12Device* self, const D3D12_SAMPLER_DESC* d,
                                          D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    (void)self;
    dx_view_sampler(d, (dx_desc*)h.ptr);
}

static void STDMETHODCALLTYPE dev_copy_simple(ID3D12Device* self, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE to,
        D3D12_CPU_DESCRIPTOR_HANDLE from, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    (void)self; (void)type;
    memmove((void*)to.ptr, (const void*)from.ptr, (size_t)n * sizeof(dx_desc));
}

static void STDMETHODCALLTYPE dev_copy(ID3D12Device* self, UINT n_to,
        const D3D12_CPU_DESCRIPTOR_HANDLE* to, const UINT* to_sizes, UINT n_from,
        const D3D12_CPU_DESCRIPTOR_HANDLE* from, const UINT* from_sizes, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    (void)self; (void)type;
    UINT fr = 0, fi = 0;
    for (UINT tr = 0; tr < n_to; tr++) {
        const UINT count = to_sizes ? to_sizes[tr] : 1u;
        for (UINT ti = 0; ti < count; ti++) {
            while (fr < n_from && fi >= (from_sizes ? from_sizes[fr] : 1u)) {
                fr++;
                fi = 0;
            }
            if (fr >= n_from)
                return;
            ((dx_desc*)to[tr].ptr)[ti] = ((const dx_desc*)from[fr].ptr)[fi++];
        }
    }
}

static HRESULT STDMETHODCALLTYPE dev_removed(ID3D12Device* self)
{
    (void)self;
    return dx.dead ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
}

static void dx_make_vtables(void)
{
    ID3D12DeviceVtbl* d = &s_device_vt;
    memset(d, 0, sizeof *d);
    d->QueryInterface = dev_query;
    d->AddRef = (void*)obj_addref;
    d->Release = (void*)obj_release_static;
    d->SetName = (void*)obj_set_name;
    d->GetNodeCount = dev_node_count;
    d->CreateCommandQueue = dev_queue;
    d->CreateCommandAllocator = dev_allocator;
    d->CreateDescriptorHeap = dev_heap;
    d->GetDescriptorHandleIncrementSize = dev_increment;
    d->CheckFeatureSupport = dev_feature;
    d->CreateFence = dev_fence;
    d->CreateCommittedResource = dev_resource;
    d->GetResourceAllocationInfo = (void*)dev_alloc_info;
    d->CreateShaderResourceView = dev_srv;
    d->CreateUnorderedAccessView = dev_uav;
    d->CreateRenderTargetView = dev_rtv;
    d->CreateDepthStencilView = dev_dsv;
    d->CreateSampler = dev_sampler;
    d->CopyDescriptorsSimple = dev_copy_simple;
    d->CopyDescriptors = dev_copy;
    d->GetDeviceRemovedReason = dev_removed;
    d->CreateQueryHeap = dev_query_heap;
    dx_shader_device(d);
    dx_fill_missing(d, sizeof *d, "ID3D12Device");

    ID3D12CommandQueueVtbl* q = &s_queue_vt;
    memset(q, 0, sizeof *q);
    q->QueryInterface = (void*)obj_query;
    q->AddRef = (void*)obj_addref;
    q->Release = (void*)obj_release_static;
    q->SetName = (void*)obj_set_name;
    q->Signal = queue_signal;
    q->GetTimestampFrequency = queue_frequency;
    dx_fill_missing(q, sizeof *q, "ID3D12CommandQueue");

    ID3D12FenceVtbl* f = &s_fence_vt;
    memset(f, 0, sizeof *f);
    f->QueryInterface = (void*)obj_query;
    f->AddRef = (void*)obj_addref;
    f->Release = fence_release;
    f->SetName = (void*)obj_set_name;
    f->GetCompletedValue = fence_completed;
    f->SetEventOnCompletion = fence_on_completion;
    f->Signal = fence_signal;
    dx_fill_missing(f, sizeof *f, "ID3D12Fence");

    ID3D12CommandAllocatorVtbl* a = &s_alloc_vt;
    memset(a, 0, sizeof *a);
    a->QueryInterface = (void*)obj_query;
    a->AddRef = (void*)obj_addref;
    a->Release = alloc_release;
    a->SetName = (void*)obj_set_name;
    a->Reset = alloc_reset;
    dx_fill_missing(a, sizeof *a, "ID3D12CommandAllocator");

    ID3D12DescriptorHeapVtbl* h = &s_heap_vt;
    memset(h, 0, sizeof *h);
    h->QueryInterface = (void*)obj_query;
    h->AddRef = (void*)obj_addref;
    h->Release = heap_release;
    h->SetName = (void*)obj_set_name;
    h->GetDesc = (void*)heap_desc;
    h->GetCPUDescriptorHandleForHeapStart = (void*)heap_cpu;
    h->GetGPUDescriptorHandleForHeapStart = (void*)heap_gpu;
    dx_fill_missing(h, sizeof *h, "ID3D12DescriptorHeap");

    ID3D12QueryHeapVtbl* qh = &s_query_vt;
    memset(qh, 0, sizeof *qh);
    qh->QueryInterface = (void*)obj_query;
    qh->AddRef = (void*)obj_addref;
    qh->Release = query_release;
    qh->SetName = (void*)obj_set_name;
    dx_fill_missing(qh, sizeof *qh, "ID3D12QueryHeap");

    dx_list_methods(d, q);   /* over the stubs filled above */
}

ID3D12Device* rsx_vk_dx_device(void)
{
    if (s_device.lpVtbl)
        return (ID3D12Device*)&s_device;
    if (rsx_vk_live_parts(&dx.vk, &dx.mem, &dx.bind, &dx.pipes, &dx.swap)) {
        DX_LOG("cannot start: Vulkan is not running\n");
        return NULL;
    }
    VkSemaphoreTypeCreateInfo ti = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
    };
    VkSemaphoreCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ti };
    VkResult r = dx.vk->fn.vkCreateSemaphore(dx.vk->device, &si, NULL, &dx.timeline);
    for (uint32_t i = 0; i < DX_OWN && r == VK_SUCCESS; i++) {
        VkCommandPoolCreateInfo pi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = dx.vk->queue_family,
        };
        s_own[i].at = 0;
        r = dx.vk->fn.vkCreateCommandPool(dx.vk->device, &pi, NULL, &s_own[i].pool);
        if (r == VK_SUCCESS) {
            VkCommandBufferAllocateInfo ai = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = s_own[i].pool,
                .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                .commandBufferCount = 1,
            };
            r = dx.vk->fn.vkAllocateCommandBuffers(dx.vk->device, &ai, &s_own[i].cmd);
        }
    }
    s_quit = 0;
    s_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    s_thread = s_wake ? CreateThread(NULL, 0, fence_thread, NULL, 0, NULL) : NULL;
    if (r != VK_SUCCESS || !s_thread) {
        DX_LOG("cannot start: the Vulkan device stand-in failed (VkResult %d)\n", (int)r);
        dx_shutdown();
        return NULL;
    }
    dx_make_vtables();
    s_queue.lpVtbl = &s_queue_vt;
    s_queue.ref = 1;
    s_device.lpVtbl = &s_device_vt;
    s_device.ref = 1;
    return (ID3D12Device*)&s_device;
}

/* ---- swap chain ---------------------------------------------------------- */
static struct {
    IDXGISwapChain3Vtbl* lpVtbl;
    volatile LONG        ref;
    dx_res*              buf[DX_SWAP_IMAGES];
    uint32_t             index;
} s_swap;
static IDXGISwapChain3Vtbl s_swap_vt;

static HRESULT STDMETHODCALLTYPE swap_buffer(IDXGISwapChain3* self, UINT i, REFIID riid, void** out)
{
    (void)self; (void)riid;
    if (!out || i >= DX_SWAP_IMAGES || !s_swap.buf[i])
        return E_INVALIDARG;
    s_swap.buf[i]->lpVtbl->AddRef((ID3D12Resource*)s_swap.buf[i]);
    *out = s_swap.buf[i];
    return S_OK;
}

static UINT STDMETHODCALLTYPE swap_index(IDXGISwapChain3* self) { (void)self; return s_swap.index; }

/* Vulkan swap chains have no DXGI refresh-count / QPC presentation statistics. */
static HRESULT STDMETHODCALLTYPE swap_frame_stats(IDXGISwapChain3* self, DXGI_FRAME_STATISTICS* stats)
{
    (void)self;
    if (!stats)
        return E_POINTER;
    memset(stats, 0, sizeof *stats);
    return DXGI_ERROR_UNSUPPORTED;
}

/* LD_FRAME_DUMP is the renderer's own copy of the back buffer, not done here. */
extern volatile int g_ps3_load_turbo;   /* cellGcmSys.c: a loading screen, presented without vsync */
static HRESULT STDMETHODCALLTYPE swap_present(IDXGISwapChain3* self, UINT sync, UINT flags)
{
    (void)self; (void)flags;
    static const float black[3] = { 0.0f, 0.0f, 0.0f };
    int rc = 0;
    const int want_vsync = sync != 0;
    AcquireSRWLockExclusive(&dx.queue_lock);
    /* A loading screen drops vsync for a few seconds. Vulkan would need a new swap
     * chain (and an idle graphics card) both times: the one with vsync stays, and a
     * picture it has no room for is skipped, so nothing waits. */
    const int loading = dx.swap && dx.swap->vsync && !want_vsync && g_ps3_load_turbo;
    if (dx.swap)
        dx.swap->no_wait = loading;
    if (dx.swap && !loading && dx.swap->vsync != want_vsync) {
        dx.swap->vsync = want_vsync;
        dx.swap->rebuild = 1;
    }
    dx_res* r = s_swap.buf[s_swap.index];
    if (dx.lost)
        rc = -1;   /* as DirectX 12: the renderer stops drawing */
    if (!dx.dead && r) {
        if (dx_res_has_new())
            rc = submit_locked(0, NULL);
        if (!rc) {
            const VkExtent2D size = { r->img.width, r->img.height };
            const int shown = rsx_vk_swapchain_present(dx.swap, black, r->img.handle, size, NULL);
            if (shown > 0 && dx.presented++ == 0) {
                DX_LOG("first image presented\n");
                fflush(stderr);
            }
            if (shown > 0 && (dx.presented % 300u) == 0u) {
                static int s_stats = -1;
                if (s_stats < 0) { const char* e = getenv("RSX_VK_STATS"); s_stats = e && e[0] == '1'; }
                if (s_stats) {
                    const unsigned long long tot_c = dx.stat_cache_hit + dx.stat_cache_miss;
                    const unsigned long long tot_b = dx.stat_bind_skip + dx.stat_bind_call;
                    DX_LOG("stats (%llu frames): set_cache %.1f%% hit (%llu/%llu), bind_skip %.1f%% (%llu/%llu), submits %llu\n",
                           dx.presented, tot_c ? 100.0 * (double)dx.stat_cache_hit / (double)tot_c : 0.0,
                           dx.stat_cache_hit, tot_c,
                           tot_b ? 100.0 * (double)dx.stat_bind_skip / (double)tot_b : 0.0,
                           dx.stat_bind_skip, tot_b, dx.stat_submits);
                    fflush(stderr);
                }
            }
            if (shown < 0)
                rc = -1;
        }
    }
    s_swap.index = (s_swap.index + 1u) % DX_SWAP_IMAGES;
    ReleaseSRWLockExclusive(&dx.queue_lock);
    return rc ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
}

IDXGISwapChain3* rsx_vk_dx_swapchain(unsigned width, unsigned height)
{
    if (s_swap.lpVtbl)
        return (IDXGISwapChain3*)&s_swap;
    if (!rsx_vk_dx_device())
        return NULL;
    if (!width || !height) {
        width = dx.swap->extent.width;
        height = dx.swap->extent.height;
    }
    if (!width || !height) {
        DX_LOG("cannot start: the back buffers would have no size\n");
        return NULL;
    }
    const D3D12_HEAP_PROPERTIES hp = { .Type = D3D12_HEAP_TYPE_DEFAULT };
    const D3D12_RESOURCE_DESC rd = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = width,
        .Height = height,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc = { 1, 0 },
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
    };
    for (uint32_t i = 0; i < DX_SWAP_IMAGES; i++) {
        if (FAILED(dx_res_create(&hp, &rd, D3D12_RESOURCE_STATE_COPY_SOURCE, &s_swap.buf[i])))
            return NULL;
        s_swap.buf[i]->is_swap = 1;
    }
    IDXGISwapChain3Vtbl* v = &s_swap_vt;
    memset(v, 0, sizeof *v);
    v->QueryInterface = (void*)obj_query;
    v->AddRef = (void*)obj_addref;
    v->Release = (void*)obj_release_static;
    v->GetBuffer = swap_buffer;
    v->Present = swap_present;
    v->GetFrameStatistics = swap_frame_stats;
    v->GetCurrentBackBufferIndex = swap_index;
    dx_fill_missing(v, sizeof *v, "IDXGISwapChain3");
    s_swap.lpVtbl = v;
    s_swap.ref = 1;
    s_swap.index = 0;
    return (IDXGISwapChain3*)&s_swap;
}

/* ---- the rest ------------------------------------------------------------ */
void rsx_vk_dx_gpu(unsigned* vendor, unsigned* device, unsigned long long* vram_mb, int* depth_bounds)
{
    *vendor = 0; *device = 0; *vram_mb = 0; *depth_bounds = 0;
    if (!rsx_vk_dx_device())
        return;
    *vendor = dx.vk->props.vendorID;
    *device = dx.vk->props.deviceID;
    *depth_bounds = dx.vk->has_depth_bounds;
    for (uint32_t i = 0; i < dx.mem->props.memoryHeapCount; i++)
        if (dx.mem->props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            *vram_mb += dx.mem->props.memoryHeaps[i].size >> 20;
}

const char* rsx_vk_dx_pipeline_cache_path(int* loaded_from_file)
{
    if (loaded_from_file)
        *loaded_from_file = 0;
    if (!dx.pipes || !dx.pipes->cache_path[0])
        return NULL;
    if (loaded_from_file)
        *loaded_from_file = dx.pipes->cache_loaded;
    return dx.pipes->cache_path;
}

void rsx_vk_dx_pipeline_cache_managed(int on)
{
    if (dx.pipes)
        dx.pipes->cache_managed = on ? 1 : 0;
}

int rsx_vk_dx_pipeline_cache_save(void)
{
    if (!dx.pipes)
        return -1;
    return rsx_vk_pipelines_save(dx.pipes);
}

void rsx_vk_dx_stop(void)
{
    if (!dx.vk)
        return;
    AcquireSRWLockExclusive(&dx.queue_lock);
    InterlockedExchange(&dx.dead, 1);
    dx.vk->fn.vkDeviceWaitIdle(dx.vk->device);
    ReleaseSRWLockExclusive(&dx.queue_lock);
    AcquireSRWLockExclusive(&s_fence_lock);
    fence_pump();
    ReleaseSRWLockExclusive(&s_fence_lock);
    DX_LOG("stopped after %llu presented images, %llu draws, %llu draws skipped\n",
           dx.presented, dx.draws, dx.draws_skipped);
    fflush(stderr);
}

void dx_shutdown(void)
{
    if (!dx.vk)
        return;
    dx.vk->fn.vkDeviceWaitIdle(dx.vk->device);
    if (s_thread) {
        InterlockedExchange(&s_quit, 1);
        SetEvent(s_wake);
        WaitForSingleObject(s_thread, INFINITE);
        CloseHandle(s_thread);
        s_thread = NULL;
    }
    if (s_wake)
        CloseHandle(s_wake);
    s_wake = NULL;
    while (s_signals) { dx_signal* s = s_signals; s_signals = s->next; free(s); }
    while (s_signal_free) { dx_signal* s = s_signal_free; s_signal_free = s->next; free(s); }
    while (s_waiters) { dx_waiter* w = s_waiters; s_waiters = w->next; free(w); }
    while (s_waiter_free) { dx_waiter* w = s_waiter_free; s_waiter_free = w->next; free(w); }
    dx_shader_shutdown();
    dx_res_shutdown();
    for (uint32_t i = 0; i < DX_OWN; i++) {
        if (s_own[i].pool)
            dx.vk->fn.vkDestroyCommandPool(dx.vk->device, s_own[i].pool, NULL);
        memset(&s_own[i], 0, sizeof s_own[i]);
    }
    if (dx.timeline)
        dx.vk->fn.vkDestroySemaphore(dx.vk->device, dx.timeline, NULL);
    memset(&s_swap, 0, sizeof s_swap);
    memset(&s_queue, 0, sizeof s_queue);
    memset(&s_device, 0, sizeof s_device);
    memset(&dx, 0, sizeof dx);
}
