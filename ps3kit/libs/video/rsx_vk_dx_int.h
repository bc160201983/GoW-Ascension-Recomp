/*
 * ps3recomp - Vulkan stand-ins for DirectX 12: what the rsx_vk_dx_*.c files share.
 *
 * rsx_vk_dx_core.c    device, queue, fences, allocators, heaps, swap chain
 * rsx_vk_dx_res.c     buffers, textures, views and samplers
 * rsx_vk_dx_shader.c  root signatures, pipelines, D3DCompile, descriptor sets
 * rsx_vk_dx_list.c    command lists: state, barriers, copies, clears, draws
 * rsx_vk_dx_test.c, rsx_vk_dx_shader_test.c, rsx_vk_dx_list_test.c
 *                     start-up tests of the above
 *
 * Images use optimal layouts matching DirectX 12 states (COMMON stays GENERAL).
 */
#ifndef PS3RECOMP_RSX_VK_DX_INT_H
#define PS3RECOMP_RSX_VK_DX_INT_H

#include "rsx_vk_dx.h"
#include "rsx_vk_pipeline.h"
#include "rsx_vk_swapchain.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DX_LOG(...) fprintf(stderr, "[vulkan] " __VA_ARGS__)
/* Unfinished work says so once (AGENTS.md). */
#define DX_NOT_DONE(...) do { static volatile LONG once_; \
    if (!InterlockedExchange(&once_, 1)) { fprintf(stderr, "[vulkan] not done: " __VA_ARGS__); fflush(stderr); } } while (0)

#define DX_SWAP_IMAGES  3u
#define DX_MAX_PARAMS   16u
#define DX_MAX_CONST    64u
#define DX_MAX_VB       16u
#define DX_MAX_SETS     4u
#define DX_MAX_DYN_OFF  8u

/* rsx_vk_live.c: what the start made. 0 on success. Takes no lock. */
int rsx_vk_live_parts(rsx_vk_device** vk, rsx_vk_memory** mem, rsx_vk_bind** bind,
                      rsx_vk_pipelines** pipes, rsx_vk_swapchain** swap);

struct dx_res;
struct dx_alloc;
struct dx_set_cache;

typedef struct dx_globals {
    rsx_vk_device*    vk;
    rsx_vk_memory*    mem;
    rsx_vk_bind*      bind;
    rsx_vk_pipelines* pipes;
    rsx_vk_swapchain* swap;
    SRWLOCK           queue_lock;     /* submits and presents */
    VkSemaphore       timeline;       /* numbers every submit */
    volatile LONG64   submitted;
    volatile LONG     dead;           /* stopped or device lost: no more submits */
    volatile LONG     lost;           /* device lost only: Present reports it */
    unsigned long long presented, draws, draws_skipped;
    unsigned long long stat_cache_hit, stat_cache_miss, stat_bind_skip, stat_bind_call, stat_submits;
} dx_globals;
extern dx_globals dx;

/* ---- resources (rsx_vk_dx_res.c) ---- */
typedef struct dx_view {
    struct dx_view*    next;
    VkImageView        view;
    rsx_vk_view_desc   key;
} dx_view;

typedef struct dx_private {
    struct dx_private* next;
    GUID               guid;
    UINT               size;
    IUnknown*          object;       /* released with the resource */
    unsigned char      data[16];
} dx_private;

typedef struct dx_res {
    ID3D12ResourceVtbl*  lpVtbl;
    volatile LONG        ref;
    uint32_t             serial;     /* 0: destroyed. The struct itself is reused */
    uint32_t             slot;       /* GPU virtual address = (slot + 1) << 40 */
    D3D12_RESOURCE_DESC  desc;
    D3D12_HEAP_TYPE      heap;
    int                  is_buffer;
    int                  zero_first; /* a new target starts zeroed, as in DirectX 12 */
    int                  pending_init;
    int32_t              upload_idx; /* index in s_uploads[], or -1 */
    uint8_t              is_swap;    /* swap chain back buffer: PRESENT (0) is TRANSFER_SRC_OPTIMAL */
    uint8_t              keep_general; /* created in COMMON (tests): stays in GENERAL */
    VkImageLayout        init_layout;
    rsx_vk_buffer        buf;
    rsx_vk_image         img;
    dx_view*             views;
    dx_private*          priv;
    uint64_t             retire_at;  /* destroyed when this submit is done */
    struct dx_res*       next;       /* on the new, retired or free list */
} dx_res;

enum { DX_NONE = 0, DX_SRV_TEX, DX_SRV_BUF, DX_UAV_TEX, DX_UAV_BUF, DX_RTV, DX_DSV, DX_SMP };

/* One descriptor of a heap. Handles are pointers to these. */
typedef struct dx_desc {
    uint8_t      kind;
    uint8_t      dim;          /* rsx_vk_tex_dim */
    uint8_t      read_only;    /* depth target that is not written */
    uint32_t     serial;       /* of res when written: a reused struct is not taken for it */
    dx_res*      res;
    VkImageView  view;
    VkSampler    sampler;
    VkDeviceSize offset, range;
    uint32_t     width, height;   /* of the mip level, for targets */
} dx_desc;

static inline int dx_desc_live(const dx_desc* d) { return d->res && d->res->serial == d->serial; }

HRESULT dx_res_create(const D3D12_HEAP_PROPERTIES* hp, const D3D12_RESOURCE_DESC* rd,
                      D3D12_RESOURCE_STATES state, dx_res** out);
VkImageLayout dx_state_layout(D3D12_RESOURCE_STATES state, const dx_res* r);
void    dx_state_sync(D3D12_RESOURCE_STATES state, int is_swap,
                      VkPipelineStageFlags2* st, VkAccessFlags2* wr, VkAccessFlags2* rw);
dx_res* dx_res_from_va(D3D12_GPU_VIRTUAL_ADDRESS va, VkDeviceSize* offset);
void    dx_res_collect(uint64_t completed);   /* destroys what the graphics card is done with */
int     dx_res_has_new(void);
void    dx_res_record_new(VkCommandBuffer cmd);  /* first layout and zeroing of new resources */
void    dx_res_flush_uploads(void);
void    dx_res_shutdown(void);                /* the graphics card must be idle */
void    dx_view_srv(ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* d, dx_desc* out);
void    dx_view_uav(ID3D12Resource* r, const D3D12_UNORDERED_ACCESS_VIEW_DESC* d, dx_desc* out);
void    dx_view_rtv(ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* d, dx_desc* out);
void    dx_view_dsv(ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* d, dx_desc* out);
void    dx_view_sampler(const D3D12_SAMPLER_DESC* d, dx_desc* out);
VkSampler dx_sampler(D3D12_FILTER filter, D3D12_TEXTURE_ADDRESS_MODE u, D3D12_TEXTURE_ADDRESS_MODE v,
                     D3D12_TEXTURE_ADDRESS_MODE w, UINT aniso, D3D12_COMPARISON_FUNC cmp,
                     float bias, float min_lod, float max_lod, const float* border);

/* ---- heaps, allocators (rsx_vk_dx_core.c) ---- */
typedef struct dx_heap {
    ID3D12DescriptorHeapVtbl*  lpVtbl;
    volatile LONG              ref;
    D3D12_DESCRIPTOR_HEAP_DESC desc;
    dx_desc*                   slots;
} dx_heap;

typedef struct dx_queries {
    ID3D12QueryHeapVtbl* lpVtbl;
    volatile LONG        ref;
    VkQueryPool          pool;
    uint32_t             count;
    int                  timestamps;   /* else occlusion */
    uint8_t              state[];      /* per query, as recorded: DX_QUERY_* */
} dx_queries;
enum { DX_QUERY_NEVER = 0, DX_QUERY_OPEN, DX_QUERY_ENDED };

#define DX_POOLS  128u
#define DX_CHUNKS 64u

typedef struct dx_alloc {
    ID3D12CommandAllocatorVtbl* lpVtbl;
    volatile LONG    ref;
    VkCommandPool    pool;
    VkCommandBuffer* cmds;
    uint32_t         n_cmds, cap_cmds, used;
    VkDescriptorPool sets[DX_POOLS];
    uint32_t         n_sets, set_at;
    rsx_vk_buffer    constants[DX_CHUNKS];   /* root constants become uniform buffers */
    uint32_t         n_constants, constant_at;
    VkDeviceSize     constant_used;
    struct dx_set_cache* set_cache;          /* lazily allocated once binds > 8 */
    uint32_t         cache_gen, binds;
    uint32_t         n_hit, n_miss, n_skip, n_bind;   /* set statistics since a list was closed */
} dx_alloc;

VkCommandBuffer dx_alloc_cmd(dx_alloc* a);   /* begun; NULL on failure */
int  dx_alloc_set(dx_alloc* a, VkDescriptorSetLayout layout, VkDescriptorSet* out);
int  dx_alloc_constants(dx_alloc* a, const void* data, VkDeviceSize size, VkBuffer* buf, VkDeviceSize* off);
int  dx_submit(uint32_t n, const VkCommandBuffer* cmds);
/* Destroys every stand-in object. Only when no other thread uses them (the test). */
void dx_shutdown(void);
int  rsx_vk_dx_test(void);

/* ---- shaders (rsx_vk_dx_shader.c) ---- */
#define DX_MAX_BINDINGS 96u

/* One binding the shaders of a pipeline declare, and where it comes from. */
typedef struct dx_binding {
    uint16_t         binding, count;
    uint8_t          set;
    uint8_t          param;        /* root parameter, 0xFF: a static sampler */
    uint8_t          root;         /* root descriptor or constants, not a table */
    uint8_t          dim;          /* expected rsx_vk_tex_dim of images */
    uint32_t         table_at;     /* first descriptor inside the table */
    VkDescriptorType type;
    VkShaderStageFlags stages;
    VkSampler        sampler;      /* static sampler */
} dx_binding;

typedef struct dx_layout {
    struct dx_layout*     next;
    uint32_t              n, n_sets;
    uint8_t               set_start[DX_MAX_SETS], set_end[DX_MAX_SETS];
    uint32_t              params[DX_MAX_SETS];   /* the root parameters each set reads, one bit each */
    dx_binding            b[DX_MAX_BINDINGS];
    VkDescriptorSetLayout sets[DX_MAX_SETS];
    VkPipelineLayout      layout;
    uint64_t              id;            /* of its contents, for the pipeline cache */
} dx_layout;

typedef struct dx_rootsig {
    ID3D12RootSignatureVtbl* lpVtbl;
    volatile LONG ref;
    ID3D12RootSignatureDeserializer* parsed;
    const D3D12_ROOT_SIGNATURE_DESC* desc;
} dx_rootsig;

typedef struct dx_pso {
    ID3D12PipelineStateVtbl* lpVtbl;
    volatile LONG ref;
    int           compute;
    rsx_vk_pso    vk;
    const dx_layout* layout;
    uint32_t      n_color;
    int           has_color[8];
    int           has_depth, depth_write;
    uint32_t      vb_mask;          /* vertex buffer slots it reads */
} dx_pso;

HRESULT dx_rootsig_create(const void* blob, SIZE_T size, dx_rootsig** out);
HRESULT dx_pso_graphics(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, dx_pso** out);
HRESULT dx_pso_compute(const D3D12_COMPUTE_PIPELINE_STATE_DESC* pd, dx_pso** out);
/* Sets the device's root signature and pipeline methods. */
void dx_shader_device(ID3D12DeviceVtbl* d);
/* Destroys the layouts. The graphics card must be idle. */
void dx_shader_shutdown(void);
int  dx_shader_test(ID3D12Device* dev);   /* 0: passed */

/* What a root parameter holds now. */
typedef struct dx_arg {
    D3D12_GPU_VIRTUAL_ADDRESS va;
    const dx_desc*            table;
    uint32_t                  n_const;
    uint32_t                  constants[DX_MAX_CONST];
} dx_arg;

/* Bound descriptor sets & dynamic offsets per bind point (Guard #8b). */
typedef struct dx_bind_state {
    const dx_layout*      l;             /* the layout the sets below were made for */
    VkDescriptorSetLayout dsl[DX_MAX_SETS];
    VkDescriptorSet       set[DX_MAX_SETS];
    uint32_t              dyn_n[DX_MAX_SETS];
    uint32_t              dyn[DX_MAX_SETS][DX_MAX_DYN_OFF];
} dx_bind_state;

/* Writes (with per-allocator cache) and binds the sets of a pipeline layout. */
int  dx_bind_cached(dx_alloc* a, VkCommandBuffer cmd, VkPipelineBindPoint point, const dx_layout* l,
                    const dx_arg* args, dx_bind_state* st, uint32_t changed);   /* changed: bits of root parameters */
int  dx_bind(dx_alloc* a, VkCommandBuffer cmd, VkPipelineBindPoint point, const dx_layout* l,
             const dx_arg* args);
void dx_set_cache_reset(dx_alloc* a);
void dx_set_cache_free(dx_alloc* a);
/* The image a binding element reads or writes now, NULL when empty. */
const dx_desc* dx_binding_image(const dx_binding* b, uint32_t element, const dx_arg* args);

/* ---- command lists (rsx_vk_dx_list.c) ---- */
HRESULT dx_list_create(dx_alloc* a, dx_pso* pso, ID3D12GraphicsCommandList** out);
VkCommandBuffer dx_list_close_for_submit(ID3D12CommandList* list);
/* Sets the device's and queue's list methods. */
void dx_list_methods(ID3D12DeviceVtbl* device, ID3D12CommandQueueVtbl* queue);
int  dx_list_test(ID3D12Device* dev);   /* 0: passed */

/* A method nobody wrote yet: says which, returns E_NOTIMPL. */
void dx_fill_missing(void* vtbl, size_t bytes, const char* what);

#endif /* PS3RECOMP_RSX_VK_DX_INT_H */
