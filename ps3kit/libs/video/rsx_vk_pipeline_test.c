/*
 * ps3recomp - Windows live renderer on Vulkan: the pipeline start-up test.
 * Runs when validation is on or RSX_VULKAN_PIPELINE_TEST=<dir> is set.
 */
#include "rsx_vk_pipeline.h"
#include "rsx_vk_shader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_LOG(...) fprintf(stderr, "[vulkan] " __VA_ARGS__)

#define PT_SIZE      4u
#define PT_THREADS   8u
#define PT_MAX_PAIRS 4096u

/* The state of the renderer's full-screen passes (ld_pp_pipeline_ex). rt UNKNOWN: depth only. */
static void pt_pp_desc(D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, DXGI_FORMAT rt)
{
    memset(pd, 0, sizeof *pd);
    pd->SampleMask = 0xFFFFFFFFu;
    pd->RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd->RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd->RasterizerState.DepthClipEnable = TRUE;
    pd->PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd->SampleDesc.Count = 1;
    if (rt != DXGI_FORMAT_UNKNOWN) {
        pd->NumRenderTargets = 1;
        pd->RTVFormats[0] = rt;
        pd->BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    } else {
        pd->DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        pd->DepthStencilState.DepthEnable = TRUE;
        pd->DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd->DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    }
}

/* Draws the built-in copy pass with dynamic rendering: a 4x4 texture into a 4x4
 * target must come back unchanged, the top row still on top. */
static int pt_copy_draw(rsx_vk_pipelines* p, const rsx_vk_pso* pso)
{
    rsx_vk_device* vk = p->bind->vk;
    rsx_vk_memory* m = p->bind->mem;
    rsx_vk_image src = {0}, dst = {0};
    rsx_vk_buffer up = {0}, rb = {0}, cb = {0};
    VkImageView sv = VK_NULL_HANDLE, dv = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    rsx_vk_oneshot os = {0};
    VkBufferImageCopy in, back;
    uint8_t want[PT_SIZE * PT_SIZE * 4u], got[PT_SIZE * PT_SIZE * 4u];
    static const float constants[8] = { 0, 0, 1, 1, 0, 0, 0, 0 };   /* pp_uv, pp_opt */
    static const float black[4] = { 0, 0, 0, 0 };
    int rc = -1;

    for (uint32_t y = 0; y < PT_SIZE; y++)
        for (uint32_t x = 0; x < PT_SIZE; x++) {
            uint8_t* t = want + (y * PT_SIZE + x) * 4u;
            t[0] = (uint8_t)(x * 60u + 15u);
            t[1] = (uint8_t)(y * 60u + 25u);
            t[2] = (uint8_t)(x * 4u + y * 16u);
            t[3] = 255;
        }
    const rsx_vk_image_desc sd = { DXGI_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D, PT_SIZE, PT_SIZE, 1, 1, 1,
                                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0 };
    rsx_vk_image_desc dd = sd;
    dd.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const rsx_vk_view_desc svd = { .type = VK_IMAGE_VIEW_TYPE_2D, .use = RSX_VK_VIEW_SAMPLED };
    const rsx_vk_view_desc dvd = { .type = VK_IMAGE_VIEW_TYPE_2D, .use = RSX_VK_VIEW_RTV };

    if (rsx_vk_image_make(m, &sd, &src) || rsx_vk_image_make(m, &dd, &dst) ||
        rsx_vk_view_make(m, &src, &svd, &sv) || rsx_vk_view_make(m, &dst, &dvd, &dv) ||
        rsx_vk_buffer_make(m, sizeof want, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, RSX_VK_MEM_UPLOAD, &up) ||
        rsx_vk_buffer_make(m, sizeof want, VK_BUFFER_USAGE_TRANSFER_DST_BIT, RSX_VK_MEM_READBACK, &rb) ||
        rsx_vk_buffer_make(m, 256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, RSX_VK_MEM_UPLOAD, &cb) ||
        rsx_vk_buffer_write(m, &up, 0, want, sizeof want) ||
        rsx_vk_buffer_write(m, &cb, 0, constants, sizeof constants) ||
        rsx_vk_image_region(&src, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, &up, 0, PT_SIZE * 4u, &in) ||
        rsx_vk_image_region(&dst, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, &rb, 0, PT_SIZE * 4u, &back))
        goto done;

    const VkDescriptorPoolSize sizes[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4 },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 2 } };
    const VkDescriptorPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = sizes };
    if (vk->fn.vkCreateDescriptorPool(vk->device, &pci, NULL, &pool) != VK_SUCCESS)
        goto done;
    const VkDescriptorSetAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &p->dsl_pp };
    if (vk->fn.vkAllocateDescriptorSets(vk->device, &ai, &set) != VK_SUCCESS)
        goto done;
    const VkDescriptorBufferInfo bi = { cb.handle, 0, sizeof constants };
    const VkDescriptorImageInfo ii = { VK_NULL_HANDLE, sv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w[6];
    memset(w, 0, sizeof w);
    for (uint32_t i = 0; i < 6; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set;
        w[i].descriptorCount = 1;
        if (i < 2) {
            w[i].dstBinding = i ? RSX_VK_BIND_VS_CB0 : RSX_VK_BIND_PP_PS_CB;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            w[i].pBufferInfo = &bi;
        } else {
            w[i].dstBinding = RSX_VK_BIND_PS_TEX_BASE + i - 2u;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            w[i].pImageInfo = &ii;
        }
    }
    vk->fn.vkUpdateDescriptorSets(vk->device, 6, w, 0, NULL);

    if (rsx_vk_oneshot_begin(vk, &os))
        goto done;
    rsx_vk_cmd_image_layout(vk, os.cmd, &src, NULL, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    rsx_vk_cmd_image_upload(vk, os.cmd, &up, &src, 1, &in);
    rsx_vk_cmd_image_layout(vk, os.cmd, &src, NULL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    rsx_vk_cmd_image_layout(vk, os.cmd, &dst, NULL, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    rsx_vk_cmd_begin_rendering(vk, os.cmd, PT_SIZE, PT_SIZE, 1, &dv, VK_NULL_HANDLE, 0, black);
    vk->fn.vkCmdBindPipeline(os.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso->pipeline);
    const D3D12_VIEWPORT view = { 0, 0, (float)PT_SIZE, (float)PT_SIZE, 0, 1 };
    const D3D12_RECT scissor = { 0, 0, (LONG)PT_SIZE, (LONG)PT_SIZE };
    rsx_vk_cmd_viewport(vk, os.cmd, &view, &scissor);
    vk->fn.vkCmdSetStencilReference(os.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    vk->fn.vkCmdSetBlendConstants(os.cmd, black);
    const uint32_t dyn[2] = { 0, 0 };
    vk->fn.vkCmdBindDescriptorSets(os.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso->layout, 0, 1, &set, 2, dyn);
    vk->fn.vkCmdDraw(os.cmd, 3, 1, 0, 0);
    rsx_vk_cmd_end_rendering(vk, os.cmd);
    rsx_vk_cmd_image_layout(vk, os.cmd, &dst, NULL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    rsx_vk_cmd_image_readback(vk, os.cmd, &dst, &rb, 1, &back);
    rsx_vk_cmd_buffer_barrier(vk, os.cmd, &rb,
        VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    if (rsx_vk_oneshot_finish(vk, &os) || rsx_vk_buffer_read(m, &rb, 0, got, sizeof got))
        goto done;
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < sizeof want; i++)
        wrong += got[i] != want[i];
    VK_LOG("pipeline test: copy pass drawn with dynamic rendering, %u wrong bytes of %u\n",
           wrong, (unsigned)sizeof want);
    rc = wrong ? -1 : 0;
done:
    if (pool) vk->fn.vkDestroyDescriptorPool(vk->device, pool, NULL);
    rsx_vk_view_free(vk, &sv);
    rsx_vk_view_free(vk, &dv);
    rsx_vk_image_free(m, &src);
    rsx_vk_image_free(m, &dst);
    rsx_vk_buffer_free(m, &up);
    rsx_vk_buffer_free(m, &rb);
    rsx_vk_buffer_free(m, &cb);
    return rc;
}

/* The renderer's built-in shaders, converted by the renderer's own D3DCompile path. */
static void pt_builtins(rsx_vk_pipelines* p, const rsx_vk_shader_hooks* hooks, unsigned* made, unsigned* failed)
{
    for (unsigned i = 0; hooks->builtin; i++) {
        rsx_vk_builtin b;
        rsx_vk_pso pso, again;
        memset(&b, 0, sizeof b);   /* freed below, also when the hook fails */
        const int r = hooks->builtin(i, &b);
        if (!r) break;
        int ok = r > 0;
        if (ok && b.vs) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
            pt_pp_desc(&pd, (DXGI_FORMAT)b.rt_format);
            if (b.blend) {   /* premultiplied alpha, as ld_pp_pipeline_ex */
                D3D12_RENDER_TARGET_BLEND_DESC* t = &pd.BlendState.RenderTarget[0];
                t->BlendEnable = TRUE;
                t->SrcBlend = D3D12_BLEND_ONE;       t->DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
                t->BlendOp = D3D12_BLEND_OP_ADD;
                t->SrcBlendAlpha = D3D12_BLEND_ZERO; t->DestBlendAlpha = D3D12_BLEND_ONE;
                t->BlendOpAlpha = D3D12_BLEND_OP_ADD;
            }
            pd.VS.pShaderBytecode = b.vs;
            pd.VS.BytecodeLength = b.vs_size;
            pd.PS.pShaderBytecode = b.code;
            pd.PS.BytecodeLength = b.size;
            ok = !rsx_vk_pipeline_graphics(p, &pd, RSX_VK_PL_PP, 0, &pso) &&
                 !rsx_vk_pipeline_graphics(p, &pd, RSX_VK_PL_PP, 0, &again) &&
                 again.pipeline == pso.pipeline;
            if (ok && i == 0 && pt_copy_draw(p, &pso))
                ok = 0;
        } else if (ok) {
            ok = !rsx_vk_pipeline_compute(p, b.code, b.size, RSX_VK_PL_CS_IMG, &pso);
        }
        if (ok) {
            (*made)++;
        } else {
            (*failed)++;
            VK_LOG("pipeline test: built-in %s failed\n", b.name ? b.name : "?");
        }
        free(b.vs);
        free(b.code);
    }
}

/* ---------------------------------------------------------------------------
 * Saved game shader pairs
 * -------------------------------------------------------------------------*/
typedef struct pt_src {
    char*  text;
    size_t len;
    void*  code;
    size_t size;
    char   stage;
} pt_src;

typedef struct pt_pair {
    uint32_t vs, ps;
    char     name[80];
} pt_pair;

typedef struct pt_set {
    const rsx_vk_shader_hooks* hooks;
    pt_src*       src;
    pt_pair*      pair;
    uint32_t      n_src, n_pair;
    volatile LONG next;
} pt_set;

static char* pt_read(const char* path, size_t* len)
{
    FILE* f = fopen(path, "rb");
    char* text = NULL;
    if (!f) return NULL;
    if (!fseek(f, 0, SEEK_END)) {
        const long n = ftell(f);
        if (n > 0 && n <= 1024 * 1024 && !fseek(f, 0, SEEK_SET) && (text = (char*)malloc((size_t)n + 1u)) != NULL) {
            if (fread(text, 1, (size_t)n, f) == (size_t)n) {
                text[n] = 0;
                *len = (size_t)n;
            } else {
                free(text);
                text = NULL;
            }
        }
    }
    fclose(f);
    return text;
}

/* Takes text. The same shader is compiled once. */
static uint32_t pt_add(pt_set* s, char stage, char* text, size_t len)
{
    for (uint32_t i = 0; i < s->n_src; i++)
        if (s->src[i].stage == stage && s->src[i].len == len && !memcmp(s->src[i].text, text, len)) {
            free(text);
            return i;
        }
    s->src[s->n_src].text = text;
    s->src[s->n_src].len = len;
    s->src[s->n_src].stage = stage;
    return s->n_src++;
}

static void pt_scan(pt_set* s, const char* dir)
{
    char pattern[MAX_PATH * 2], path[MAX_PATH * 2];
    WIN32_FIND_DATAA fd;
    snprintf(pattern, sizeof pattern, "%s\\*.vs.txt", dir);
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        size_t vl = 0, pl = 0;
        snprintf(path, sizeof path, "%s\\%s", dir, fd.cFileName);
        char* ext = strstr(path, ".vs.txt");
        char* vs = pt_read(path, &vl);
        char* ps = NULL;
        if (ext) {
            memcpy(ext, ".ps.txt", 7);
            ps = pt_read(path, &pl);
        }
        if (!vs || !ps) {
            free(vs);
            free(ps);
            continue;
        }
        pt_pair* p = &s->pair[s->n_pair++];
        snprintf(p->name, sizeof p->name, "%s", fd.cFileName);
        p->vs = pt_add(s, 'V', vs, vl);
        p->ps = pt_add(s, 'P', ps, pl);
    } while (s->n_pair < PT_MAX_PAIRS && FindNextFileA(h, &fd));
    FindClose(h);
}

static DWORD WINAPI pt_compile_thread(void* arg)
{
    pt_set* s = (pt_set*)arg;
    for (;;) {
        const uint32_t i = (uint32_t)InterlockedIncrement(&s->next) - 1u;
        if (i >= s->n_src) break;
        pt_src* c = &s->src[i];
        char* alt = c->stage == 'P' && s->hooks->rewrite_ps_regs ? s->hooks->rewrite_ps_regs(c->text, c->len) : NULL;
        char* err = NULL;
        if (s->hooks->compile(c->stage, alt ? alt : c->text, alt ? strlen(alt) : c->len, 0, &c->code, &c->size, &err)) {
            c->code = NULL;
            VK_LOG("pipeline test: a %s shader did not compile: %.300s\n",
                   c->stage == 'V' ? "vertex" : "pixel", err ? err : "?");
        }
        free(err);
        free(alt);
    }
    rsx_vk_shader_thread_release();
    return 0;
}

static void pt_compile_all(pt_set* s)
{
    HANDLE t[PT_THREADS];
    DWORD n = 0;
    for (uint32_t i = 0; i < PT_THREADS; i++) {
        t[n] = CreateThread(NULL, 8u << 20, pt_compile_thread, s, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        if (t[n]) n++;
    }
    if (!n) {
        pt_compile_thread(s);
        return;
    }
    WaitForMultipleObjects(n, t, TRUE, INFINITE);
    for (DWORD i = 0; i < n; i++)
        CloseHandle(t[i]);
}

/* A plain draw state for a saved pair: every input it declares, every target it writes. */
static int pt_pair_desc(const pt_src* vs, const pt_src* ps, D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd,
                        D3D12_INPUT_ELEMENT_DESC* il)
{
    rsx_vk_reflect vr, pr;
    uint32_t n = 0, targets = 1;
    if (rsx_vk_spirv_reflect(vs->code, vs->size, &vr) || rsx_vk_spirv_reflect(ps->code, ps->size, &pr))
        return -1;
    pt_pp_desc(pd, DXGI_FORMAT_R8G8B8A8_UNORM);
    for (uint32_t i = 0; i < vr.n_in && n < 16u; i++) {
        if (_strnicmp(vr.in[i].semantic, "ATTR", 4))
            return -1;
        const UINT attr = (UINT)atoi(vr.in[i].semantic + 4);
        il[n++] = (D3D12_INPUT_ELEMENT_DESC){ "ATTR", attr,
            vr.in[i].is_uint ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32G32B32A32_FLOAT,
            0, attr * 16u, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
    }
    pd->InputLayout.pInputElementDescs = n ? il : NULL;
    pd->InputLayout.NumElements = n;
    for (uint32_t i = 0; i < pr.n_out; i++)
        if (!_strnicmp(pr.out[i].semantic, "SV_Target", 9)) {
            const uint32_t at = (uint32_t)atoi(pr.out[i].semantic + 9);
            if (at < 8u && at + 1u > targets) targets = at + 1u;
        }
    pd->NumRenderTargets = targets;
    for (uint32_t i = 0; i < targets; i++)
        pd->RTVFormats[i] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd->DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    pd->DepthStencilState.DepthEnable = TRUE;
    pd->DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd->DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    pd->VS.pShaderBytecode = vs->code;
    pd->VS.BytecodeLength = vs->size;
    pd->PS.pShaderBytecode = ps->code;
    pd->PS.BytecodeLength = ps->size;
    return 0;
}

/* Blend factors, stencil, culling, depth bias and depth clamp, to check their translation. */
static void pt_variant(D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd)
{
    D3D12_RENDER_TARGET_BLEND_DESC* b = &pd->BlendState.RenderTarget[0];
    D3D12_DEPTH_STENCIL_DESC* d = &pd->DepthStencilState;
    b->BlendEnable = TRUE;
    b->SrcBlend = D3D12_BLEND_ALPHA_FACTOR;
    b->DestBlend = D3D12_BLEND_INV_BLEND_FACTOR;
    b->BlendOp = D3D12_BLEND_OP_REV_SUBTRACT;
    b->SrcBlendAlpha = D3D12_BLEND_ONE;
    b->DestBlendAlpha = D3D12_BLEND_ZERO;
    b->BlendOpAlpha = D3D12_BLEND_OP_MAX;
    pd->RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    pd->RasterizerState.FrontCounterClockwise = TRUE;
    pd->RasterizerState.DepthClipEnable = FALSE;
    pd->RasterizerState.DepthBias = -2;
    pd->RasterizerState.SlopeScaledDepthBias = 1.5f;
    d->StencilEnable = TRUE;
    d->StencilReadMask = 0x7F;
    d->StencilWriteMask = 0x3F;
    d->FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
    d->FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_INCR_SAT;
    d->FrontFace.StencilPassOp = D3D12_STENCIL_OP_DECR;
    d->FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
    d->BackFace.StencilFailOp = D3D12_STENCIL_OP_ZERO;
    d->BackFace.StencilDepthFailOp = D3D12_STENCIL_OP_INVERT;
    d->BackFace.StencilPassOp = D3D12_STENCIL_OP_REPLACE;
    d->BackFace.StencilFunc = D3D12_COMPARISON_FUNC_NOT_EQUAL;
}

/* A GP_PULL vertex shader: set 3 is only in the layouts the stand-in makes, not in the fixed ones used here. */
static int pt_pulls(const pt_src* vs)
{
    rsx_vk_reflect r;
    if (!vs->code || rsx_vk_spirv_reflect(vs->code, vs->size, &r))
        return 0;
    for (uint32_t i = 0; i < r.n_res; i++)
        if (r.res[i].set == RSX_VK_PULL_SET)
            return 1;
    return 0;
}

static void pt_game_pairs(rsx_vk_pipelines* p, const rsx_vk_shader_hooks* hooks, const char* dir,
                          unsigned* pairs, unsigned* shaders, unsigned* per_unit, unsigned* failed)
{
    pt_set s;
    memset(&s, 0, sizeof s);
    s.hooks = hooks;
    s.src = (pt_src*)calloc(PT_MAX_PAIRS * 2u, sizeof *s.src);
    s.pair = (pt_pair*)calloc(PT_MAX_PAIRS, sizeof *s.pair);
    if (s.src && s.pair) {
        pt_scan(&s, dir);
        pt_compile_all(&s);
        for (uint32_t i = 0; i < s.n_pair; i++) {
            const pt_src* vs = &s.src[s.pair[i].vs];
            const pt_src* ps = &s.src[s.pair[i].ps];
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
            D3D12_INPUT_ELEMENT_DESC il[16];
            rsx_vk_pso pso;
            if (pt_pulls(vs))
                continue;
            int ok = vs->code && ps->code && !pt_pair_desc(vs, ps, &pd, il) &&
                     !rsx_vk_pipeline_graphics(p, &pd, RSX_VK_PL_GAME, 0, &pso);
            if (ok) {
                (*pairs)++;
                *per_unit += pso.per_unit != 0;
                if (i == 0) {
                    pt_variant(&pd);
                    ok = !rsx_vk_pipeline_graphics(p, &pd, RSX_VK_PL_GAME, 1, &pso);
                }
            }
            if (!ok) {
                (*failed)++;
                VK_LOG("pipeline test: game pair %s failed\n", s.pair[i].name);
            }
        }
        *shaders = s.n_src;
    } else {
        (*failed)++;
    }
    for (uint32_t i = 0; s.src && i < s.n_src; i++) {
        free(s.src[i].text);
        free(s.src[i].code);
    }
    free(s.src);
    free(s.pair);
}

/* Verifies unused fragment outputs (SV_TARGET1..3 on a 1-RT pipeline) are stripped cleanly
 * and pass spirv-val. */
static int pt_strip_mrt_test(rsx_vk_pipelines* p)
{
    static const char vs_hlsl[] =
        "float4 main(uint id : SV_VertexID) : SV_Position {\n"
        "    float2 t = float2((id << 1) & 2, id & 2);\n"
        "    return float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
        "}\n";
    static const char ps_hlsl[] =
        "struct PSOutput {\n"
        "    float4 t0 : SV_TARGET0; float4 t1 : SV_TARGET1;\n"
        "    float4 t2 : SV_TARGET2; float4 t3 : SV_TARGET3;\n"
        "};\n"
        "PSOutput main(float4 pos : SV_Position) {\n"
        "    PSOutput o;\n"
        "    o.t0 = float4(0.25, 0.5, 0.75, 1.0);\n"
        "    o.t1 = float4(1.0, 0.0, 0.0, 1.0);\n"
        "    o.t2 = float4(0.0, 1.0, 0.0, 1.0);\n"
        "    o.t3 = float4(0.0, 0.0, 1.0, 1.0);\n"
        "    return o;\n"
        "}\n";
    void *vs = NULL, *ps = NULL, *stripped = NULL;
    size_t vs_sz = 0, ps_sz = 0, stripped_sz = 0;
    char *err = NULL;
    char val_err[256] = {0};
    int val_ran = 0;
    int rc = -1;
    if (rsx_vk_shader_compile('V', "main", vs_hlsl, sizeof vs_hlsl - 1u, 0, &vs, &vs_sz, &err) ||
        rsx_vk_shader_compile('P', "main", ps_hlsl, sizeof ps_hlsl - 1u, 0, &ps, &ps_sz, &err)) {
        VK_LOG("pipeline test: mrt strip compile failed: %s\n", err ? err : "?");
        goto done;
    }
    const VkFormat one_rt[1] = { VK_FORMAT_R8G8B8A8_UNORM };
    const int sr = rsx_vk_spirv_strip_unused_outputs(ps, ps_sz, 1u, one_rt, &stripped, &stripped_sz);
    rsx_vk_reflect r_before, r_after;
    if (sr != 1 || rsx_vk_spirv_reflect(ps, ps_sz, &r_before) ||
        rsx_vk_spirv_reflect(stripped, stripped_sz, &r_after) ||
        r_before.n_out != 4u || r_after.n_out != 1u || r_after.out[0].location != 0u) {
        VK_LOG("pipeline test: mrt strip reflect mismatch (sr=%d before=%u after=%u)\n",
               sr, r_before.n_out, r_after.n_out);
        goto done;
    }
    if (rsx_vk_shader_validate_spirv(p->bind->vk, stripped, stripped_sz, NULL, &val_ran, val_err, sizeof val_err)) {
        VK_LOG("pipeline test: stripped mrt SPIR-V invalid: %s\n", val_err);
        goto done;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    pt_pp_desc(&pd, DXGI_FORMAT_R8G8B8A8_UNORM);
    pd.VS.pShaderBytecode = vs;
    pd.VS.BytecodeLength = vs_sz;
    pd.PS.pShaderBytecode = ps;
    pd.PS.BytecodeLength = ps_sz;
    rsx_vk_pso pso1, pso4;
    if (rsx_vk_pipeline_graphics(p, &pd, RSX_VK_PL_PP, 0, &pso1)) {
        VK_LOG("pipeline test: 1-RT pipeline from 4-output PS failed\n");
        goto done;
    }
    pd.NumRenderTargets = 4;
    for (UINT i = 0; i < 4; i++) {
        pd.RTVFormats[i] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    if (rsx_vk_pipeline_graphics(p, &pd, RSX_VK_PL_PP, 0, &pso4) || pso4.pipeline == pso1.pipeline) {
        VK_LOG("pipeline test: 4-RT pipeline from 4-output PS failed\n");
        goto done;
    }
    rc = 0;
done:
    free(err);
    free(vs);
    free(ps);
    free(stripped);
    return rc;
}

int rsx_vk_pipeline_test(rsx_vk_pipelines* p, const rsx_vk_shader_hooks* hooks, const char* dir)
{
    if (!p || !p->bind || !hooks || !hooks->builtin)
        return -1;
    const LONG before = p->bind->vk->validation_errors;
    const ULONGLONG start = GetTickCount64();
    unsigned builtins = 0, pairs = 0, shaders = 0, per_unit = 0, failed = 0;
    pt_builtins(p, hooks, &builtins, &failed);
    if (pt_strip_mrt_test(p))
        failed++;
    if (dir && dir[0])
        pt_game_pairs(p, hooks, dir, &pairs, &shaders, &per_unit, &failed);
    /* A loaded cache is left alone: the renderer's ready list names that file by size and time. */
    if (!p->cache_loaded)
        rsx_vk_pipelines_save(p);
    const LONG errors = p->bind->vk->validation_errors - before;
    const int ok = builtins && !failed && !errors;
    VK_LOG("pipeline test: %s (built-ins=%u, game pairs=%u from %u shaders, per-unit=%u, failures=%u, "
           "validation_errors=%ld, %llu ms)\n", ok ? "PASSED" : "FAILED", builtins, pairs, shaders, per_unit,
           failed, errors, (unsigned long long)(GetTickCount64() - start));
    fflush(stderr);
    return ok ? 0 : -1;
}
