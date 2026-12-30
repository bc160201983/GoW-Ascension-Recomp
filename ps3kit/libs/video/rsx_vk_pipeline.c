/*
 * ps3recomp - Windows live renderer on Vulkan: pipelines, the pipeline cache
 * and dynamic rendering. See rsx_vk_pipeline.h.
 */
#include "rsx_vk_pipeline.h"
#include "rsx_vk_shader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_LOG(...) fprintf(stderr, "[vulkan] " __VA_ARGS__)

#define PL_TABLE_CAP 131072u   /* power of two, used up to 3/4; one PC had 25,900 recorded pipelines */
#define PL_MAX_ATTR  16u
#define PL_MAX_RT    8u
#define PL_CACHE_MAX 0x7FFFFFFFu   /* what ftell can tell; 23,000 pipelines take several hundred MB */

/* Everything a pipeline is made from. Zeroed, filled, then hashed and compared as bytes. */
typedef struct pl_key {
    uint64_t vs_hash, ps_hash, layout_id;   /* layout_id: RSX_VK_PL_GIVEN only */
    uint32_t vs_size, ps_size, kind, depth_bounds;
    uint32_t n_attr, n_bind;
    VkVertexInputAttributeDescription attr[PL_MAX_ATTR];
    VkVertexInputBindingDescription   bind[PL_MAX_ATTR];
    uint32_t depth_clamp, cull, front, bias_on;
    float    bias_constant, bias_slope;
    uint32_t depth_test, depth_write, depth_op, stencil_on;
    VkStencilOpState stencil_front, stencil_back;
    uint32_t n_color;
    VkFormat color[PL_MAX_RT];
    VkFormat depth, stencil;
    VkPipelineColorBlendAttachmentState blend[PL_MAX_RT];
} pl_key;

struct rsx_vk_pso_entry {
    uint64_t   hash;
    pl_key     key;
    rsx_vk_pso pso;
};

static uint64_t pl_hash(const void* data, size_t size)
{
    const uint8_t* p = (const uint8_t*)data;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < size; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h ? h : 1ull;
}

/* ---------------------------------------------------------------------------
 * SPIR-V reflection
 * -------------------------------------------------------------------------*/
typedef struct spv_id {
    uint32_t    op, a, b, location, binding, set, flags;
    const char* name;
} spv_id;

#define SPV_BUILTIN     1u
#define SPV_LOCATION    2u
#define SPV_BINDING     4u
#define SPV_BUFFERBLOCK 8u
#define SPV_ARRAYED     16u

/* One bound variable of a module. -1: more than there is room for. */
static int pl_resource(const spv_id* id, uint32_t bound, uint32_t type, uint32_t sc,
                       const spv_id* v, rsx_vk_reflect* out)
{
    uint32_t count = 1;
    if (id[type].op == 28u) {   /* array: its length is a constant */
        const uint32_t len = id[type].b;
        count = len < bound && id[len].op == 43u ? id[len].a : 0u;
        type = id[type].a < bound ? id[type].a : 0u;
    }
    const spv_id* t = &id[type];
    rsx_vk_resource r = { .set = v->set, .binding = v->binding, .count = count };
    if (sc == 0u && t->op == 25u && t->a >= 1u && t->a <= 3u && !(t->flags & SPV_ARRAYED)) {
        r.type = t->b == 2u ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        r.dim = t->a == 3u ? RSX_VK_DIM_CUBE : t->a == 2u ? RSX_VK_DIM_3D : RSX_VK_DIM_2D;
    } else if (sc == 0u && t->op == 26u) {
        r.type = VK_DESCRIPTOR_TYPE_SAMPLER;
    } else if (sc != 0u && t->op == 30u) {
        r.type = sc == 12u || (t->flags & SPV_BUFFERBLOCK) ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                                           : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    } else {
        count = 0;
    }
    if (!count) {
        out->unsupported = 1;
        return 0;
    }
    if (out->n_res >= RSX_VK_MAX_RESOURCES)
        return -1;
    out->res[out->n_res++] = r;
    return 0;
}

int rsx_vk_spirv_reflect(const void* spirv, size_t size, rsx_vk_reflect* out)
{
    const uint32_t* w = (const uint32_t*)spirv;
    const size_t n = size / 4u;
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (!spirv || size < 20u || (size & 3u) || w[0] != RSX_VK_SPIRV_MAGIC) return -1;
    const uint32_t bound = w[3];
    if (!bound || bound > (1u << 22)) return -1;
    spv_id* id = (spv_id*)calloc(bound, sizeof *id);
    if (!id) return -1;
    int rc = 0;
    for (size_t i = 5; i < n; ) {
        const uint32_t len = w[i] >> 16, op = w[i] & 0xFFFFu;
        const uint32_t* a = w + i + 1;
        if (!len || len > n - i) { rc = -1; break; }
        if (op == 15u && len >= 4u) {                         /* OpEntryPoint */
            snprintf(out->entry, sizeof out->entry, "%.*s", (int)((len - 3u) * 4u), (const char*)(a + 2));
        } else if (op == 5u && len >= 3u && a[0] < bound) {   /* OpName */
            if (memchr(a + 1, 0, (size_t)(len - 2u) * 4u)) id[a[0]].name = (const char*)(a + 1);
        } else if (op == 71u && len >= 3u && a[0] < bound) {  /* OpDecorate */
            spv_id* t = &id[a[0]];
            if (a[1] == 11u) t->flags |= SPV_BUILTIN;
            else if (a[1] == 3u) t->flags |= SPV_BUFFERBLOCK;
            else if (len >= 4u && a[1] == 30u) { t->flags |= SPV_LOCATION; t->location = a[2]; }
            else if (len >= 4u && a[1] == 33u) { t->flags |= SPV_BINDING; t->binding = a[2]; }
            else if (len >= 4u && a[1] == 34u) t->set = a[2];
        } else if (op == 21u && len >= 4u && a[0] < bound) {  /* int: a = signedness */
            id[a[0]].op = op; id[a[0]].a = a[2];
        } else if (op == 25u && len >= 9u && a[0] < bound) {   /* image: a = Dim, b = Sampled */
            id[a[0]].op = op; id[a[0]].a = a[2]; id[a[0]].b = a[6];
            if (a[4]) id[a[0]].flags |= SPV_ARRAYED;
        } else if ((op == 22u || op == 26u || op == 30u) && len >= 2u && a[0] < bound) {   /* float, sampler, struct */
            id[a[0]].op = op;
        } else if ((op == 23u || op == 28u || op == 29u) && len >= 3u && a[0] < bound) {   /* vector, arrays */
            id[a[0]].op = op; id[a[0]].a = a[1];
            if (op == 28u && len >= 4u) id[a[0]].b = a[2];
        } else if (op == 43u && len >= 4u && a[1] < bound) {  /* constant */
            id[a[1]].op = op; id[a[1]].a = a[2];
        } else if (op == 32u && len >= 4u && a[0] < bound) {  /* pointer */
            id[a[0]].op = op; id[a[0]].a = a[2];
        } else if (op == 59u && len >= 4u && a[0] < bound && a[1] < bound) {  /* OpVariable */
            const spv_id* v = &id[a[1]];
            const uint32_t sc = a[2];
            uint32_t type = id[a[0]].op == 32u ? id[a[0]].a : 0u;
            if (type >= bound) type = 0;
            if (sc == 9u) out->push_constants = 1;
            if ((sc == 0u || sc == 2u || sc == 12u) && (v->flags & SPV_BINDING) &&
                pl_resource(id, bound, type, sc, v, out)) { rc = -1; break; }
            if (sc == 0u && id[type].op == 25u && (v->flags & SPV_BINDING) && v->set == 0u &&
                v->binding >= RSX_VK_BIND_PS_TEX_BASE &&
                v->binding < RSX_VK_BIND_PS_TEX_BASE + RSX_VK_PS_TEX_SLOTS)
                out->per_unit_textures = 1;
            if ((sc == 1u || sc == 3u) && !(v->flags & SPV_BUILTIN) && (v->flags & SPV_LOCATION)) {
                rsx_vk_stage_var* list = sc == 1u ? out->in : out->out;
                uint32_t* count = sc == 1u ? &out->n_in : &out->n_out;
                const char* name = v->name ? v->name : "";
                const char* dot = strstr(name, ".var.");
                if (*count >= RSX_VK_MAX_STAGE_IO) { rc = -1; break; }
                rsx_vk_stage_var* s = &list[(*count)++];
                const uint32_t comp = id[type].op == 23u ? id[type].a : type;
                snprintf(s->semantic, sizeof s->semantic, "%s", dot ? dot + 5 : name);
                s->location = v->location;
                s->is_uint = comp < bound && id[comp].op == 21u && id[comp].a == 0u;
            }
        }
        i += len;
    }
    free(id);
    return rc;
}

static void spv_unmark_id(uint8_t* flags, uint32_t bound, uint32_t id)
{
    if (id < bound)
        flags[id] &= (uint8_t)~8u;
}

int rsx_vk_spirv_strip_unused_outputs(const void* spirv, size_t size, uint32_t n_color,
                                      const VkFormat* color, void** out_spirv, size_t* out_size)
{
    if (!out_spirv || !out_size)
        return -1;
    *out_spirv = NULL;
    *out_size = 0;
    const uint32_t* w = (const uint32_t*)spirv;
    const size_t n = size / 4u;
    if (!spirv || size < 20u || (size & 3u) || w[0] != RSX_VK_SPIRV_MAGIC)
        return -1;
    const uint32_t bound = w[3];
    if (!bound || bound > (1u << 22))
        return -1;

    uint8_t* flags = (uint8_t*)calloc(bound, sizeof *flags);
    uint32_t* loc = (uint32_t*)calloc(bound, sizeof *loc);
    if (!flags || !loc) {
        free(flags);
        free(loc);
        return -1;
    }

    /* Pass 1: find BuiltIn, Location, and Output OpVariable declarations. */
    for (size_t i = 5; i < n; ) {
        const uint32_t len = w[i] >> 16, op = w[i] & 0xFFFFu;
        const uint32_t* a = w + i + 1;
        if (!len || len > n - i) { free(flags); free(loc); return -1; }
        if (op == 71u && len >= 3u && a[0] < bound) {           /* OpDecorate */
            if (a[1] == 11u) flags[a[0]] |= 1u;                 /* BuiltIn */
            else if (a[1] == 30u && len >= 4u) { flags[a[0]] |= 2u; loc[a[0]] = a[2]; }
        } else if (op == 59u && len >= 4u && a[1] < bound && a[2] == 3u) {  /* Output OpVariable */
            flags[a[1]] |= 4u;
        }
        i += len;
    }

    uint32_t n_cand = 0;
    for (uint32_t id = 0; id < bound; id++) {
        if ((flags[id] & 7u) != 6u)   /* Output + Location, not BuiltIn */
            continue;
        if (loc[id] >= n_color || !color || color[loc[id]] == VK_FORMAT_UNDEFINED) {
            flags[id] |= 8u;
            n_cand++;
        }
    }
    if (!n_cand) {
        free(flags);
        free(loc);
        return 0;
    }

    /* Pass 2: only strip outputs whose sole function-body uses are direct OpStore pointers. */
    int in_func = 0;
    for (size_t i = 5; i < n; ) {
        const uint32_t len = w[i] >> 16, op = w[i] & 0xFFFFu;
        const uint32_t* a = w + i + 1;
        if (op == 54u) in_func = 1;
        else if (op == 56u) in_func = 0;
        else if (!in_func) {
            if (op == 75u || op == 332u) {                      /* OpGroupDecorate / OpDecorateId */
                for (uint32_t k = 0; k + 1u < len; k++) spv_unmark_id(flags, bound, a[k]);
            } else if (op == 59u && len >= 5u) {                /* OpVariable initializer */
                spv_unmark_id(flags, bound, a[3]);
            }
        } else {
            if (op == 62u && len >= 3u) {                       /* OpStore: a[0] ptr ok, a[1] obj not */
                spv_unmark_id(flags, bound, a[1]);
            } else if (op == 61u && len >= 4u) {                /* OpLoad */
                spv_unmark_id(flags, bound, a[2]);
            } else if ((op == 63u || op == 64u) && len >= 3u) { /* OpCopyMemory* */
                spv_unmark_id(flags, bound, a[0]);
                spv_unmark_id(flags, bound, a[1]);
            } else if ((op == 65u || op == 66u || op == 67u || op == 70u || op == 83u ||
                        op == 117u || op == 124u) && len >= 4u) {
                spv_unmark_id(flags, bound, a[2]);              /* AccessChain / CopyObject / Bitcast */
            } else if ((op == 401u || op == 402u || op == 403u) && len >= 5u) {
                spv_unmark_id(flags, bound, a[2]);
                spv_unmark_id(flags, bound, a[3]);
            } else if (op == 169u && len >= 6u) {               /* OpSelect */
                spv_unmark_id(flags, bound, a[3]);
                spv_unmark_id(flags, bound, a[4]);
            } else if (op == 57u && len >= 4u) {                /* OpFunctionCall */
                for (uint32_t k = 3; k + 1u < len; k++) spv_unmark_id(flags, bound, a[k]);
            } else if (op == 245u && len >= 4u) {               /* OpPhi */
                for (uint32_t k = 2; k + 1u < len; k += 2u) spv_unmark_id(flags, bound, a[k]);
            } else if (op == 12u && len >= 5u) {                /* OpExtInst */
                for (uint32_t k = 4; k + 1u < len; k++) spv_unmark_id(flags, bound, a[k]);
            } else if (op >= 227u && op <= 243u) {              /* OpAtomic* */
                for (uint32_t k = 0; k + 1u < len; k++) spv_unmark_id(flags, bound, a[k]);
            }
        }
        i += len;
    }

    n_cand = 0;
    for (uint32_t id = 0; id < bound; id++)
        if (flags[id] & 8u)
            n_cand++;
    if (!n_cand) {
        free(flags);
        free(loc);
        return 0;
    }

    /* Pass 3: emit SPIR-V without the stripped Output variables, decorations, names, or stores. */
    uint32_t* dst = (uint32_t*)malloc(size);
    if (!dst) {
        free(flags);
        free(loc);
        return -1;
    }
    memcpy(dst, w, 5u * sizeof(uint32_t));
    size_t out_n = 5;
    for (size_t i = 5; i < n; ) {
        const uint32_t len = w[i] >> 16, op = w[i] & 0xFFFFu;
        const uint32_t* a = w + i + 1;
        if (op == 15u && len >= 4u) {                           /* OpEntryPoint */
            uint32_t k = 2;
            while (k + 1u < len && !memchr(&a[k], 0, 4))
                k++;
            const uint32_t iface = k + 1u;
            const size_t start = out_n;
            dst[out_n++] = w[i];
            for (uint32_t j = 0; j + 1u < len; j++) {
                if (j >= iface && a[j] < bound && (flags[a[j]] & 8u))
                    continue;
                dst[out_n++] = a[j];
            }
            dst[start] = ((uint32_t)(out_n - start) << 16) | op;
        } else if ((op == 5u || op == 6u || op == 71u || op == 5632u) &&
                   len >= 2u && a[0] < bound && (flags[a[0]] & 8u)) {
            /* omit OpName / OpMemberName / OpDecorate / OpDecorateString for stripped output */
        } else if (op == 59u && len >= 4u && a[1] < bound && (flags[a[1]] & 8u)) {
            /* omit OpVariable */
        } else if (op == 62u && len >= 3u && a[0] < bound && (flags[a[0]] & 8u)) {
            /* omit OpStore to stripped output */
        } else {
            memcpy(dst + out_n, w + i, (size_t)len * sizeof(uint32_t));
            out_n += len;
        }
        i += len;
    }
    free(flags);
    free(loc);
    *out_spirv = dst;
    *out_size = out_n * sizeof(uint32_t);
    return 1;
}

/* ---------------------------------------------------------------------------
 * DirectX 12 description -> key
 * -------------------------------------------------------------------------*/
static VkStencilOp pl_stencil_op(D3D12_STENCIL_OP op)
{
    return (op >= 1 && op <= 8) ? (VkStencilOp)(op - 1) : VK_STENCIL_OP_KEEP;   /* same order */
}

static VkCompareOp pl_compare(D3D12_COMPARISON_FUNC f)
{
    return (f >= 1 && f <= 8) ? (VkCompareOp)(f - 1) : VK_COMPARE_OP_ALWAYS;     /* same order */
}

static int pl_factor(D3D12_BLEND b, VkBlendFactor* out)
{
    switch (b) {
    case D3D12_BLEND_ZERO:             *out = VK_BLEND_FACTOR_ZERO; return 0;
    case D3D12_BLEND_ONE:              *out = VK_BLEND_FACTOR_ONE; return 0;
    case D3D12_BLEND_SRC_COLOR:        *out = VK_BLEND_FACTOR_SRC_COLOR; return 0;
    case D3D12_BLEND_INV_SRC_COLOR:    *out = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; return 0;
    case D3D12_BLEND_SRC_ALPHA:        *out = VK_BLEND_FACTOR_SRC_ALPHA; return 0;
    case D3D12_BLEND_INV_SRC_ALPHA:    *out = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; return 0;
    case D3D12_BLEND_DEST_ALPHA:       *out = VK_BLEND_FACTOR_DST_ALPHA; return 0;
    case D3D12_BLEND_INV_DEST_ALPHA:   *out = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; return 0;
    case D3D12_BLEND_DEST_COLOR:       *out = VK_BLEND_FACTOR_DST_COLOR; return 0;
    case D3D12_BLEND_INV_DEST_COLOR:   *out = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR; return 0;
    case D3D12_BLEND_SRC_ALPHA_SAT:    *out = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE; return 0;
    case D3D12_BLEND_BLEND_FACTOR:     *out = VK_BLEND_FACTOR_CONSTANT_COLOR; return 0;
    case D3D12_BLEND_INV_BLEND_FACTOR: *out = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR; return 0;
    case D3D12_BLEND_ALPHA_FACTOR:     *out = VK_BLEND_FACTOR_CONSTANT_ALPHA; return 0;
    case D3D12_BLEND_INV_ALPHA_FACTOR: *out = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; return 0;
    default: return -1;
    }
}

static VkStencilOpState pl_stencil(const D3D12_DEPTH_STENCILOP_DESC* f, uint32_t read, uint32_t write)
{
    VkStencilOpState s;
    s.failOp = pl_stencil_op(f->StencilFailOp);
    s.passOp = pl_stencil_op(f->StencilPassOp);
    s.depthFailOp = pl_stencil_op(f->StencilDepthFailOp);
    s.compareOp = pl_compare(f->StencilFunc);
    s.compareMask = read;
    s.writeMask = write;
    s.reference = 0;   /* set per draw */
    return s;
}

static int pl_state(rsx_vk_pipelines* p, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, pl_key* k)
{
    const D3D12_RASTERIZER_DESC* r = &pd->RasterizerState;
    const VkFormat depth24 = p->bind->mem->depth24;
    rsx_vk_format f;
    if (pd->PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE ||
        r->FillMode != D3D12_FILL_MODE_SOLID || r->DepthBiasClamp != 0.0f ||
        pd->SampleDesc.Count > 1 || pd->GS.BytecodeLength) {
        VK_LOG("not done: pipeline with lines, wireframe, depth bias clamp, MSAA or a geometry shader\n");
        return -1;
    }
    k->depth_clamp = !r->DepthClipEnable;
    k->cull = r->CullMode == D3D12_CULL_MODE_FRONT ? VK_CULL_MODE_FRONT_BIT
            : r->CullMode == D3D12_CULL_MODE_BACK ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    /* With the negative viewport height the framebuffer winding is DirectX's. */
    k->front = r->FrontCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    k->bias_on = r->DepthBias != 0 || r->SlopeScaledDepthBias != 0.0f;
    if (k->bias_on) {
        k->bias_constant = (float)r->DepthBias;
        k->bias_slope = r->SlopeScaledDepthBias;
    }
    k->n_color = pd->NumRenderTargets > PL_MAX_RT ? PL_MAX_RT : pd->NumRenderTargets;
    for (uint32_t i = 0; i < k->n_color; i++) {
        const D3D12_RENDER_TARGET_BLEND_DESC* b =
            &pd->BlendState.RenderTarget[pd->BlendState.IndependentBlendEnable ? i : 0];
        VkPipelineColorBlendAttachmentState* o = &k->blend[i];
        if (pd->RTVFormats[i] != DXGI_FORMAT_UNKNOWN) {
            if (rsx_vk_format_find(pd->RTVFormats[i], depth24, &f)) {
                VK_LOG("pipeline: unknown target format %d\n", (int)pd->RTVFormats[i]);
                return -1;
            }
            k->color[i] = f.format;
        }
        o->colorWriteMask = b->RenderTargetWriteMask & 0xFu;   /* same bits */
        if (b->LogicOpEnable) {
            VK_LOG("not done: logic op blending\n");
            return -1;
        }
        if (!b->BlendEnable)
            continue;
        o->blendEnable = VK_TRUE;
        if (pl_factor(b->SrcBlend, &o->srcColorBlendFactor) || pl_factor(b->DestBlend, &o->dstColorBlendFactor) ||
            pl_factor(b->SrcBlendAlpha, &o->srcAlphaBlendFactor) || pl_factor(b->DestBlendAlpha, &o->dstAlphaBlendFactor)) {
            VK_LOG("not done: a blend factor of this pipeline (dual source)\n");
            return -1;
        }
        o->colorBlendOp = b->BlendOp ? (VkBlendOp)(b->BlendOp - 1) : VK_BLEND_OP_ADD;          /* same order */
        o->alphaBlendOp = b->BlendOpAlpha ? (VkBlendOp)(b->BlendOpAlpha - 1) : VK_BLEND_OP_ADD;
    }
    if (pd->DSVFormat != DXGI_FORMAT_UNKNOWN) {
        const D3D12_DEPTH_STENCIL_DESC* d = &pd->DepthStencilState;
        if (rsx_vk_format_find(pd->DSVFormat, depth24, &f)) {
            VK_LOG("pipeline: unknown depth format %d\n", (int)pd->DSVFormat);
            return -1;
        }
        k->depth = f.format;
        if (f.aspects & VK_IMAGE_ASPECT_STENCIL_BIT)
            k->stencil = f.format;
        k->depth_test = d->DepthEnable != 0;
        k->depth_write = d->DepthEnable && d->DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL;
        k->depth_op = pl_compare(d->DepthFunc);
        if (d->StencilEnable && k->stencil) {
            k->stencil_on = 1;
            k->stencil_front = pl_stencil(&d->FrontFace, d->StencilReadMask, d->StencilWriteMask);
            k->stencil_back = pl_stencil(&d->BackFace, d->StencilReadMask, d->StencilWriteMask);
        }
    }
    return 0;
}

/* DirectX matches elements to the shader by semantic; Vulkan by location number. */
static int pl_vertex_input(rsx_vk_pipelines* p, const D3D12_INPUT_LAYOUT_DESC* il,
                           const rsx_vk_reflect* vs, pl_key* k)
{
    uint32_t next[PL_MAX_ATTR] = {0};
    uint32_t used = 0;
    for (UINT i = 0; i < il->NumElements; i++) {
        const D3D12_INPUT_ELEMENT_DESC* e = &il->pInputElementDescs[i];
        rsx_vk_format f;
        char want[40];
        if (e->InputSlot >= PL_MAX_ATTR || rsx_vk_format_find(e->Format, p->bind->mem->depth24, &f) ||
            e->InstanceDataStepRate > 1) {
            VK_LOG("not done: vertex element with slot %u, format %d, step rate %u\n",
                   e->InputSlot, (int)e->Format, e->InstanceDataStepRate);
            return -1;
        }
        const uint32_t off = e->AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT
                           ? next[e->InputSlot] : e->AlignedByteOffset;
        next[e->InputSlot] = off + f.block_bytes;
        snprintf(want, sizeof want, "%s%u", e->SemanticName, e->SemanticIndex);
        for (uint32_t v = 0; v < vs->n_in; v++) {
            if (_stricmp(vs->in[v].semantic, want) &&
                !(e->SemanticIndex == 0 && !_stricmp(vs->in[v].semantic, e->SemanticName)))
                continue;
            if (k->n_attr >= PL_MAX_ATTR) return -1;
            k->attr[k->n_attr++] = (VkVertexInputAttributeDescription){
                vs->in[v].location, e->InputSlot, f.format, off };
            used |= 1u << v;
            uint32_t b = 0;
            while (b < k->n_bind && k->bind[b].binding != e->InputSlot) b++;
            if (b == k->n_bind)   /* the stride is set with the buffer, as in DirectX */
                k->bind[k->n_bind++] = (VkVertexInputBindingDescription){ e->InputSlot, 0,
                    e->InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA
                        ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX };
            break;
        }
    }
    for (uint32_t v = 0; v < vs->n_in; v++)
        if (!(used & (1u << v))) {
            VK_LOG("pipeline: vertex input %s has no element in the input layout\n", vs->in[v].semantic);
            return -1;
        }
    return 0;
}

/* DXC numbers locations by declaration order in each stage on its own: check they agree. */
static int pl_check_interface(const rsx_vk_reflect* vs, const rsx_vk_reflect* ps)
{
    for (uint32_t i = 0; i < ps->n_in; i++) {
        uint32_t j = 0;
        while (j < vs->n_out && _stricmp(vs->out[j].semantic, ps->in[i].semantic)) j++;
        if (j == vs->n_out || vs->out[j].location != ps->in[i].location) {
            VK_LOG("pipeline: pixel input %s at location %u does not match the vertex output\n",
                   ps->in[i].semantic, ps->in[i].location);
            return -1;
        }
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Creation and the in-memory table
 * -------------------------------------------------------------------------*/
static int pl_create_graphics(rsx_vk_pipelines* p, const pl_key* k,
                              const D3D12_SHADER_BYTECODE* vs, const char* vs_entry,
                              const D3D12_SHADER_BYTECODE* ps, const char* ps_entry,
                              VkPipelineLayout layout, VkPipeline* out)
{
    rsx_vk_device* vk = p->bind->vk;
    VkShaderModule vm = VK_NULL_HANDLE, pm = VK_NULL_HANDLE;
    void* stripped_ps = NULL;
    size_t stripped_ps_size = 0;
    const void* ps_code = ps->pShaderBytecode;
    size_t ps_size = ps->BytecodeLength;
    int rc = -1;
    if (ps_size && rsx_vk_spirv_strip_unused_outputs(ps_code, ps_size, k->n_color, k->color,
                                                     &stripped_ps, &stripped_ps_size) > 0) {
        ps_code = stripped_ps;
        ps_size = stripped_ps_size;
    }
    if (rsx_vk_shader_create_module(vk, vs->pShaderBytecode, vs->BytecodeLength, &vm) ||
        (ps_size &&
         rsx_vk_shader_create_module(vk, ps_code, ps_size, &pm))) {
        VK_LOG("pipeline: a shader module could not be made\n");
    } else {
        const VkPipelineShaderStageCreateInfo stages[2] = {
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vm, .pName = vs_entry },
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = pm, .pName = ps_entry },
        };
        const VkPipelineVertexInputStateCreateInfo vi = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .vertexBindingDescriptionCount = k->n_bind, .pVertexBindingDescriptions = k->bind,
            .vertexAttributeDescriptionCount = k->n_attr, .pVertexAttributeDescriptions = k->attr };
        const VkPipelineInputAssemblyStateCreateInfo ia = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
        const VkPipelineViewportStateCreateInfo vp = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .viewportCount = 1, .scissorCount = 1 };
        const VkPipelineRasterizationStateCreateInfo rs = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .depthClampEnable = k->depth_clamp, .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = k->cull, .frontFace = (VkFrontFace)k->front,
            .depthBiasEnable = k->bias_on, .depthBiasConstantFactor = k->bias_constant,
            .depthBiasSlopeFactor = k->bias_slope, .lineWidth = 1.0f };
        const VkPipelineMultisampleStateCreateInfo ms = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
        const VkPipelineDepthStencilStateCreateInfo ds = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
            .depthTestEnable = k->depth_test, .depthWriteEnable = k->depth_write,
            .depthCompareOp = (VkCompareOp)k->depth_op, .depthBoundsTestEnable = k->depth_bounds,
            .stencilTestEnable = k->stencil_on, .front = k->stencil_front, .back = k->stencil_back,
            .maxDepthBounds = 1.0f };
        const VkPipelineColorBlendStateCreateInfo cb = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = k->n_color, .pAttachments = k->blend };
        VkDynamicState dyn[6] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
            VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
        uint32_t n_dyn = 4;
        if (k->depth_bounds) dyn[n_dyn++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS;
        if (k->n_bind) dyn[n_dyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;
        const VkPipelineDynamicStateCreateInfo dy = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
            .dynamicStateCount = n_dyn, .pDynamicStates = dyn };
        const VkPipelineRenderingCreateInfo rend = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
            .colorAttachmentCount = k->n_color, .pColorAttachmentFormats = k->color,
            .depthAttachmentFormat = k->depth, .stencilAttachmentFormat = k->stencil };
        const VkGraphicsPipelineCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rend,
            .stageCount = pm ? 2u : 1u, .pStages = stages, .pVertexInputState = &vi,
            .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
            .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
            .pDynamicState = &dy, .layout = layout };
        const VkResult r = vk->fn.vkCreateGraphicsPipelines(vk->device, p->cache, 1, &ci, NULL, out);
        if (r == VK_SUCCESS) rc = 0;
        else VK_LOG("pipeline: vkCreateGraphicsPipelines failed (VkResult %d)\n", (int)r);
    }
    if (vm) vk->fn.vkDestroyShaderModule(vk->device, vm, NULL);
    if (pm) vk->fn.vkDestroyShaderModule(vk->device, pm, NULL);
    free(stripped_ps);
    return rc;
}

/* The lock is held. */
static int pl_find(const rsx_vk_pipelines* p, const pl_key* k, uint64_t h, rsx_vk_pso* out)
{
    for (uint32_t i = 0; i < PL_TABLE_CAP; i++) {
        const rsx_vk_pso_entry* e = p->table[(uint32_t)(h + i) & (PL_TABLE_CAP - 1u)];
        if (!e) return 0;
        if (e->hash == h && !memcmp(&e->key, k, sizeof *k)) {
            *out = e->pso;
            return 1;
        }
    }
    return 0;
}

static int pl_lookup(rsx_vk_pipelines* p, const pl_key* k, uint64_t h, rsx_vk_pso* out)
{
    AcquireSRWLockExclusive(&p->lock);
    const int found = pl_find(p, k, h, out);
    if (found) p->reused++;
    ReleaseSRWLockExclusive(&p->lock);
    return found;
}

/* Keeps a new pipeline, or takes the one another thread made meanwhile. */
static int pl_keep(rsx_vk_pipelines* p, const pl_key* k, uint64_t h, rsx_vk_pso* pso)
{
    rsx_vk_device* vk = p->bind->vk;
    rsx_vk_pso other;
    rsx_vk_pso_entry* e = NULL;
    int rc = 0;
    AcquireSRWLockExclusive(&p->lock);
    if (pl_find(p, k, h, &other)) {
        vk->fn.vkDestroyPipeline(vk->device, pso->pipeline, NULL);
        *pso = other;
    } else if (p->count >= PL_TABLE_CAP / 4u * 3u || !(e = (rsx_vk_pso_entry*)malloc(sizeof *e))) {
        vk->fn.vkDestroyPipeline(vk->device, pso->pipeline, NULL);
        memset(pso, 0, sizeof *pso);
        VK_LOG("pipeline: the pipeline table is full\n");
        rc = -1;
    } else {
        uint32_t i = (uint32_t)h & (PL_TABLE_CAP - 1u);
        while (p->table[i]) i = (i + 1u) & (PL_TABLE_CAP - 1u);
        e->hash = h;
        memcpy(&e->key, k, sizeof *k);
        e->pso = *pso;
        p->table[i] = e;
        p->count++;
        p->created++;
    }
    ReleaseSRWLockExclusive(&p->lock);
    return rc;
}

/* given: the layout of RSX_VK_PL_GIVEN, else VK_NULL_HANDLE and kind picks one. */
static int pl_graphics(rsx_vk_pipelines* p, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd,
                       rsx_vk_layout_kind kind, VkPipelineLayout given, uint64_t layout_id,
                       int depth_bounds, rsx_vk_pso* out)
{
    rsx_vk_reflect vr, pr;
    pl_key k;
    if (!p || !p->bind || !pd || !out)
        return -1;
    memset(out, 0, sizeof *out);
    memset(&pr, 0, sizeof pr);
    if (rsx_vk_spirv_reflect(pd->VS.pShaderBytecode, pd->VS.BytecodeLength, &vr) ||
        (pd->PS.BytecodeLength &&
         rsx_vk_spirv_reflect(pd->PS.pShaderBytecode, pd->PS.BytecodeLength, &pr))) {
        VK_LOG("pipeline: a shader is not SPIR-V\n");
        return -1;
    }
    if (vr.push_constants || pr.push_constants) {
        VK_LOG("pipeline: a shader declares push constants; constants go through uniform buffers\n");
        return -1;
    }
    memset(&k, 0, sizeof k);
    k.vs_hash = pl_hash(pd->VS.pShaderBytecode, pd->VS.BytecodeLength);
    k.vs_size = (uint32_t)pd->VS.BytecodeLength;
    if (pd->PS.BytecodeLength) {
        k.ps_hash = pl_hash(pd->PS.pShaderBytecode, pd->PS.BytecodeLength);
        k.ps_size = (uint32_t)pd->PS.BytecodeLength;
    }
    k.kind = (uint32_t)kind;
    k.layout_id = layout_id;
    if (pl_check_interface(&vr, &pr) || pl_vertex_input(p, &pd->InputLayout, &vr, &k) || pl_state(p, pd, &k))
        return -1;
    k.depth_bounds = depth_bounds && p->bind->vk->has_depth_bounds && k.depth;
    /* A target the pixel shader does not write keeps its picture in DirectX 12;
     * in Vulkan the written value is undefined unless it is masked. */
    for (uint32_t t = 0; t < k.n_color; t++) {
        uint32_t o = 0;
        while (o < pr.n_out && pr.out[o].location != t) o++;
        if (o == pr.n_out) k.blend[t].colorWriteMask = 0;
    }
    const uint64_t h = pl_hash(&k, sizeof k);
    if (pl_lookup(p, &k, h, out)) {
        if (given) out->layout = given;   /* an identical layout may have been made again */
        return 0;
    }
    out->per_unit = kind == RSX_VK_PL_GAME && pr.per_unit_textures;
    out->depth_bounds = (int)k.depth_bounds;
    out->layout = given ? given : kind == RSX_VK_PL_PP ? p->layout_pp
                : out->per_unit ? p->bind->layout_gfx_unit : p->bind->layout_gfx_array;
    if (pl_create_graphics(p, &k, &pd->VS, vr.entry, &pd->PS, pr.entry, out->layout, &out->pipeline))
        return -1;
    if (pl_keep(p, &k, h, out))
        return -1;
    if (given) out->layout = given;
    return 0;
}

int rsx_vk_pipeline_graphics(rsx_vk_pipelines* p, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd,
                             rsx_vk_layout_kind kind, int depth_bounds, rsx_vk_pso* out)
{
    if (kind != RSX_VK_PL_GAME && kind != RSX_VK_PL_PP)
        return -1;
    return pl_graphics(p, pd, kind, VK_NULL_HANDLE, 0, depth_bounds, out);
}

int rsx_vk_pipeline_graphics_layout(rsx_vk_pipelines* p, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd,
                                    VkPipelineLayout layout, uint64_t layout_id, int depth_bounds,
                                    rsx_vk_pso* out)
{
    if (!layout)
        return -1;
    return pl_graphics(p, pd, RSX_VK_PL_GIVEN, layout, layout_id, depth_bounds, out);
}

static int pl_compute(rsx_vk_pipelines* p, const void* spirv, size_t size, rsx_vk_layout_kind kind,
                      VkPipelineLayout given, uint64_t layout_id, rsx_vk_pso* out)
{
    rsx_vk_reflect cr;
    pl_key k;
    if (!p || !p->bind || !out)
        return -1;
    memset(out, 0, sizeof *out);
    if (rsx_vk_spirv_reflect(spirv, size, &cr) || cr.push_constants) {
        VK_LOG("pipeline: compute shader is not SPIR-V or declares push constants\n");
        return -1;
    }
    memset(&k, 0, sizeof k);
    k.ps_hash = pl_hash(spirv, size);
    k.ps_size = (uint32_t)size;
    k.kind = (uint32_t)kind;
    k.layout_id = layout_id;
    const uint64_t h = pl_hash(&k, sizeof k);
    if (pl_lookup(p, &k, h, out)) {
        if (given) out->layout = given;
        return 0;
    }
    rsx_vk_device* vk = p->bind->vk;
    VkShaderModule mod = VK_NULL_HANDLE;
    if (rsx_vk_shader_create_module(vk, spirv, size, &mod))
        return -1;
    out->layout = given ? given
                : kind == RSX_VK_PL_CS_IMG ? p->bind->layout_cs_img : p->bind->layout_cs_buf;
    const VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = mod, .pName = cr.entry },
        .layout = out->layout };
    const VkResult r = vk->fn.vkCreateComputePipelines(vk->device, p->cache, 1, &ci, NULL, &out->pipeline);
    vk->fn.vkDestroyShaderModule(vk->device, mod, NULL);
    if (r != VK_SUCCESS) {
        VK_LOG("pipeline: vkCreateComputePipelines failed (VkResult %d)\n", (int)r);
        return -1;
    }
    if (pl_keep(p, &k, h, out))
        return -1;
    if (given) out->layout = given;
    return 0;
}

int rsx_vk_pipeline_compute(rsx_vk_pipelines* p, const void* spirv, size_t size,
                            rsx_vk_layout_kind kind, rsx_vk_pso* out)
{
    if (kind != RSX_VK_PL_CS_IMG && kind != RSX_VK_PL_CS_BUF)
        return -1;
    return pl_compute(p, spirv, size, kind, VK_NULL_HANDLE, 0, out);
}

int rsx_vk_pipeline_compute_layout(rsx_vk_pipelines* p, const void* spirv, size_t size,
                                   VkPipelineLayout layout, uint64_t layout_id, rsx_vk_pso* out)
{
    if (!layout)
        return -1;
    return pl_compute(p, spirv, size, RSX_VK_PL_GIVEN, layout, layout_id, out);
}

/* ---------------------------------------------------------------------------
 * The full-screen passes' layout and the cache on disk
 * -------------------------------------------------------------------------*/
static int pl_pp_layout(rsx_vk_pipelines* p)
{
    rsx_vk_device* vk = p->bind->vk;
    /* As ld_pp_init's static samplers: clamped, point and linear, both with point mips. */
    const rsx_vk_sampler_desc point = { .wrap_u = 3, .wrap_v = 3, .wrap_w = 3, .max_aniso = 1,
                                        .max_lod = VK_LOD_CLAMP_NONE };
    rsx_vk_sampler_desc linear = point;
    linear.min_filter = 1;
    linear.mag_filter = 1;
    const VkSampler smp[2] = { rsx_vk_sampler_get(p->bind, &point), rsx_vk_sampler_get(p->bind, &linear) };
    if (!smp[0] || !smp[1])
        return -1;
    VkDescriptorSetLayoutBinding b[8];
    uint32_t n = 0;
    b[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_PP_PS_CB, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    b[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_VS_CB0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL };
    for (uint32_t i = 0; i < 4; i++)
        b[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_PS_TEX_BASE + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    for (uint32_t i = 0; i < 2; i++)
        b[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_PS_SMP_BASE + i, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &smp[i] };
    const VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = n, .pBindings = b };
    if (vk->fn.vkCreateDescriptorSetLayout(vk->device, &dci, NULL, &p->dsl_pp) != VK_SUCCESS)
        return -1;
    const VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &p->dsl_pp };
    return vk->fn.vkCreatePipelineLayout(vk->device, &lci, NULL, &p->layout_pp) == VK_SUCCESS ? 0 : -1;
}

static char s_cache_dir[MAX_PATH];
void rsx_vk_pipelines_cache_dir(const char* dir)
{
    snprintf(s_cache_dir, sizeof s_cache_dir, "%s", dir ? dir : "");
}

static int pl_cache_open(rsx_vk_pipelines* p)
{
    rsx_vk_device* vk = p->bind->vk;
    const VkPhysicalDeviceProperties* pr = &vk->props;
    const char* env = getenv("RSX_VULKAN_PIPELINE_CACHE");
    uint8_t* data = NULL;
    size_t size = 0;
    if (env && env[0])
        snprintf(p->cache_path, sizeof p->cache_path, "%s", env);
    else
        snprintf(p->cache_path, sizeof p->cache_path, "%s\\rsx_vk_pipeline_cache_%04x_%04x.bin",
                 s_cache_dir[0] ? s_cache_dir : "scratch", pr->vendorID, pr->deviceID);
    FILE* f = fopen(p->cache_path, "rb");
    if (f) {
        if (!fseek(f, 0, SEEK_END)) {
            const long n = ftell(f);
            if (n >= 32 && (unsigned long)n <= PL_CACHE_MAX && !fseek(f, 0, SEEK_SET) &&
                (data = (uint8_t*)malloc((size_t)n)) != NULL && fread(data, 1, (size_t)n, f) == (size_t)n)
                size = (size_t)n;
            else
                VK_LOG("pipeline cache: %s (%ld bytes) cannot be used\n", p->cache_path, n);
        }
        fclose(f);
    }
    if (size) {   /* another card's or driver's cache is not used */
        uint32_t h[4];
        memcpy(h, data, sizeof h);
        if (h[0] < 32u || h[1] != (uint32_t)VK_PIPELINE_CACHE_HEADER_VERSION_ONE || h[2] != pr->vendorID ||
            h[3] != pr->deviceID || memcmp(data + 16, pr->pipelineCacheUUID, VK_UUID_SIZE))
            size = 0;
    }
    VkPipelineCacheCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = size, .pInitialData = size ? data : NULL };
    VkResult r = vk->fn.vkCreatePipelineCache(vk->device, &ci, NULL, &p->cache);
    if (r != VK_SUCCESS && size) {
        ci.initialDataSize = 0;
        ci.pInitialData = NULL;
        size = 0;
        r = vk->fn.vkCreatePipelineCache(vk->device, &ci, NULL, &p->cache);
    }
    free(data);
    p->cache_loaded = (r == VK_SUCCESS && size > 0);
    VK_LOG("pipeline cache: %zu bytes loaded from %s\n", size, p->cache_path);
    return r == VK_SUCCESS ? 0 : -1;
}

int rsx_vk_pipelines_save(rsx_vk_pipelines* p)
{
    if (!p || !p->cache) return -1;
    rsx_vk_device* vk = p->bind->vk;
    size_t size = 0;
    void* data = NULL;
    VkResult r = VK_INCOMPLETE;   /* another thread may add a pipeline between the two calls */
    for (int i = 0; i < 4 && r == VK_INCOMPLETE; i++) {
        free(data);
        data = NULL;
        if (vk->fn.vkGetPipelineCacheData(vk->device, p->cache, &size, NULL) != VK_SUCCESS || !size ||
            !(data = malloc(size)))
            return -1;
        r = vk->fn.vkGetPipelineCacheData(vk->device, p->cache, &size, data);
    }
    if (r != VK_SUCCESS) {
        free(data);
        return -1;
    }
    char tmp[MAX_PATH + 8];
    CreateDirectoryA("scratch", NULL);
    snprintf(tmp, sizeof tmp, "%s.tmp", p->cache_path);
    FILE* f = fopen(tmp, "wb");
    int ok = f && fwrite(data, 1, size, f) == size;
    if (f && fclose(f)) ok = 0;
    ok = ok && MoveFileExA(tmp, p->cache_path, MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileA(tmp);
    free(data);
    return ok ? 0 : -1;
}

int rsx_vk_pipelines_init(rsx_vk_pipelines* p, rsx_vk_bind* b)
{
    memset(p, 0, sizeof *p);
    if (!b || !b->vk || !b->vk->device)
        return -1;
    p->bind = b;
    InitializeSRWLock(&p->lock);
    p->table = (rsx_vk_pso_entry**)calloc(PL_TABLE_CAP, sizeof *p->table);
    if (!p->table || pl_pp_layout(p) || pl_cache_open(p)) {
        VK_LOG("pipeline: could not start the pipeline system\n");
        rsx_vk_pipelines_shutdown(p);
        return -1;
    }
    return 0;
}

void rsx_vk_pipelines_shutdown(rsx_vk_pipelines* p)
{
    if (!p || !p->bind) return;
    rsx_vk_device* vk = p->bind->vk;
    if (vk && vk->device) {
        vk->fn.vkDeviceWaitIdle(vk->device);
        if (p->count && !p->cache_managed) rsx_vk_pipelines_save(p);
        for (uint32_t i = 0; p->table && i < PL_TABLE_CAP; i++)
            if (p->table[i]) {
                vk->fn.vkDestroyPipeline(vk->device, p->table[i]->pso.pipeline, NULL);
                free(p->table[i]);
            }
        if (p->layout_pp) vk->fn.vkDestroyPipelineLayout(vk->device, p->layout_pp, NULL);
        if (p->dsl_pp) vk->fn.vkDestroyDescriptorSetLayout(vk->device, p->dsl_pp, NULL);
        if (p->cache) vk->fn.vkDestroyPipelineCache(vk->device, p->cache, NULL);
    }
    free(p->table);
    if (p->created) VK_LOG("pipelines: %u made, %u reused\n", p->created, p->reused);
    memset(p, 0, sizeof *p);
}

/* ---------------------------------------------------------------------------
 * Dynamic rendering
 * -------------------------------------------------------------------------*/
void rsx_vk_cmd_begin_rendering(rsx_vk_device* vk, VkCommandBuffer cmd, uint32_t width, uint32_t height,
                                uint32_t color_count, const VkImageView* colors, VkImageView depth,
                                int has_stencil, const float* clear_color)
{
    VkRenderingAttachmentInfo col[PL_MAX_RT];
    if (color_count > PL_MAX_RT) color_count = PL_MAX_RT;
    memset(col, 0, sizeof col);
    for (uint32_t i = 0; i < color_count; i++) {
        col[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        col[i].imageView = colors[i];
        col[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        col[i].loadOp = clear_color ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        col[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (clear_color) memcpy(col[i].clearValue.color.float32, clear_color, 4 * sizeof(float));
    }
    const VkRenderingAttachmentInfo ds = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = depth,
        .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
    const VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { { 0, 0 }, { width, height } }, .layerCount = 1,
        .colorAttachmentCount = color_count, .pColorAttachments = col,
        .pDepthAttachment = depth ? &ds : NULL,
        .pStencilAttachment = depth && has_stencil ? &ds : NULL };
    vk->fn.vkCmdBeginRendering(cmd, &ri);
}

void rsx_vk_cmd_end_rendering(rsx_vk_device* vk, VkCommandBuffer cmd)
{
    vk->fn.vkCmdEndRendering(cmd);
}

void rsx_vk_cmd_viewport(rsx_vk_device* vk, VkCommandBuffer cmd, const D3D12_VIEWPORT* v,
                         const D3D12_RECT* scissor)
{
    const VkViewport vp = { v->TopLeftX, v->TopLeftY + v->Height, v->Width, -v->Height,
                            v->MinDepth, v->MaxDepth };
    const int32_t x = scissor->left > 0 ? (int32_t)scissor->left : 0;
    const int32_t y = scissor->top > 0 ? (int32_t)scissor->top : 0;
    const VkRect2D sc = { { x, y },
        { scissor->right > x ? (uint32_t)(scissor->right - x) : 0u,
          scissor->bottom > y ? (uint32_t)(scissor->bottom - y) : 0u } };
    vk->fn.vkCmdSetViewport(cmd, 0, 1, &vp);
    vk->fn.vkCmdSetScissor(cmd, 0, 1, &sc);
}
