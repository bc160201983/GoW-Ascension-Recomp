/*
 * ps3recomp - Windows live renderer on Vulkan: the drawing test of the command
 * recorder. Runs at start when validation is on.
 *
 * Six frames (more than are in flight) draw into a colour and a depth/stencil
 * target, sample the result into a second target and read that and the stencil
 * back. Every pixel of every frame is compared.
 */
#include "rsx_vk_cmd.h"
#include "rsx_vk_shader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_LOG(...) fprintf(stderr, "[vulkan] " __VA_ARGS__)

#define CT_SIZE        64u
#define CT_FRAMES      6u
#define CT_QUADS       7u
#define CT_PIXELS      (CT_SIZE * CT_SIZE)
#define CT_FRAME_BYTES (CT_PIXELS * 5u)   /* colour, then stencil */

static const char ct_vs[] =
    "cbuffer C : register(b0) { float4 shift; }; "
    "struct I { float3 pos : POSITION; float4 col : COLOR; }; "
    "struct O { float4 pos : SV_Position; float4 col : COLOR0; }; "
    "O main(I i) { O o; o.pos = float4(i.pos.xy + shift.xy, i.pos.z, 1.0); o.col = i.col; return o; }";
static const char ct_ps[] =
    "cbuffer P : register(b1) { float4 tint; }; "
    "float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target0 { return col * tint; }";
static const char ct_ps_copy[] =
    "Texture2D<float4> src : register(t0); "
    "float4 main(float4 pos : SV_Position) : SV_Target0 { return src.Load(int3(pos.xy, 0)); }";

typedef struct ct_shader {
    void*  code;
    size_t size;
} ct_shader;

typedef struct ct_vertex {
    float   x, y, z;
    uint8_t color[4];
} ct_vertex;

enum { CT_DEPTH, CT_STENCIL, CT_CULL, CT_BOUNDS, CT_BLEND, CT_COPY, CT_PSOS };

typedef struct ct_test {
    rsx_vk_surface color, depth, copy;
    rsx_vk_buffer  readback;
    rsx_vk_pso     pso[CT_PSOS];
    int            bounds;
} ct_test;

static int ct_compile(char stage, const char* hlsl, ct_shader* out)
{
    char* err = NULL;
    const int r = rsx_vk_shader_compile(stage, "main", hlsl, strlen(hlsl), 0,
                                        &out->code, &out->size, &err);
    if (r)
        VK_LOG("drawing test: a shader did not compile: %s\n", err ? err : "(no message)");
    free(err);
    return r;
}

static void ct_desc(D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, const ct_shader* vs,
                    const ct_shader* ps, int has_depth)
{
    static const D3D12_INPUT_ELEMENT_DESC elements[2] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
          D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12,
          D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };
    memset(pd, 0, sizeof *pd);
    pd->VS.pShaderBytecode = vs->code;
    pd->VS.BytecodeLength = vs->size;
    pd->PS.pShaderBytecode = ps->code;
    pd->PS.BytecodeLength = ps->size;
    pd->InputLayout.pInputElementDescs = elements;
    pd->InputLayout.NumElements = 2;
    pd->SampleMask = 0xFFFFFFFFu;
    pd->SampleDesc.Count = 1;
    pd->PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd->RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd->RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd->RasterizerState.DepthClipEnable = TRUE;
    pd->NumRenderTargets = 1;
    pd->RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd->BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (has_depth)
        pd->DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
}

static int ct_pipelines(rsx_vk_pipelines* p, ct_test* t, const ct_shader* vs,
                        const ct_shader* ps, const ct_shader* copy)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    D3D12_DEPTH_STENCIL_DESC* d = &pd.DepthStencilState;

    ct_desc(&pd, vs, ps, 1);   /* depth less with writes, stencil replace */
    d->DepthEnable = TRUE;
    d->DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    d->DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    d->StencilEnable = TRUE;
    d->StencilReadMask = 0xFF;
    d->StencilWriteMask = 0xFF;
    d->FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
    d->FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    d->FrontFace.StencilPassOp = D3D12_STENCIL_OP_REPLACE;
    d->FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d->BackFace = d->FrontFace;
    if (rsx_vk_pipeline_graphics(p, &pd, RSX_VK_PL_GAME, 0, &t->pso[CT_DEPTH]))
        return -1;

    d->DepthEnable = FALSE;    /* only where the stencil is equal */
    d->FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
    d->FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
    d->BackFace = d->FrontFace;
    if (rsx_vk_pipeline_graphics(p, &pd, RSX_VK_PL_GAME, 0, &t->pso[CT_STENCIL]))
        return -1;

    ct_desc(&pd, vs, ps, 1);
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    if (rsx_vk_pipeline_graphics(p, &pd, RSX_VK_PL_GAME, 0, &t->pso[CT_CULL]))
        return -1;

    ct_desc(&pd, vs, ps, 1);
    if (rsx_vk_pipeline_graphics(p, &pd, RSX_VK_PL_GAME, 1, &t->pso[CT_BOUNDS]))
        return -1;

    ct_desc(&pd, vs, ps, 1);
    D3D12_RENDER_TARGET_BLEND_DESC* b = &pd.BlendState.RenderTarget[0];
    b->BlendEnable = TRUE;
    b->SrcBlend = D3D12_BLEND_BLEND_FACTOR;
    b->DestBlend = D3D12_BLEND_ZERO;
    b->BlendOp = D3D12_BLEND_OP_ADD;
    b->SrcBlendAlpha = D3D12_BLEND_ONE;
    b->DestBlendAlpha = D3D12_BLEND_ZERO;
    b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    if (rsx_vk_pipeline_graphics(p, &pd, RSX_VK_PL_GAME, 0, &t->pso[CT_BLEND]))
        return -1;

    ct_desc(&pd, vs, copy, 0);
    return rsx_vk_pipeline_graphics(p, &pd, RSX_VK_PL_GAME, 0, &t->pso[CT_COPY]);
}

static void ct_tint(uint32_t frame, uint8_t t[3])
{
    t[0] = (uint8_t)(40u + 30u * frame);
    t[1] = (uint8_t)(220u - 25u * frame);
    t[2] = (uint8_t)(90u + 20u * frame);
}

/* x0, x1, y0, y1 (y up, as in DirectX), z, colour. Corners: top left, top right,
 * bottom left, bottom right. */
static void ct_vertices(ct_vertex* out)
{
    static const struct { float x0, x1, y0, y1, z; uint8_t c[4]; } q[CT_QUADS] = {
        { -1.0f,   0.0f,  -1.0f,    1.0f,   0.3f, { 255, 255, 255, 255 } },  /* left half, in front */
        { -1.0f,   1.0f,  -0.875f,  1.0f,   0.7f, { 255, 0, 0, 255 } },      /* behind, not the last 4 rows */
        { -1.0f,   1.0f,  -1.0f,    1.0f,   0.5f, { 0, 255, 0, 255 } },      /* stencil and scissor */
        { -0.75f, -0.5f,   0.5f,    0.75f,  0.5f, { 255, 0, 255, 255 } },    /* mark, moved right by 1 */
        { -1.0f,   1.0f,  -1.0f,    1.0f,   0.5f, { 255, 255, 255, 255 } },  /* whole target */
        { -1.0f,   1.0f,  -1.0f,    1.0f,   0.5f, { 0, 255, 255, 255 } },    /* depth bounds */
        {  0.5f,   0.75f, -0.5f,   -0.25f,  0.5f, { 255, 255, 255, 255 } },  /* blend factor */
    };
    for (uint32_t i = 0; i < CT_QUADS; i++)
        for (uint32_t v = 0; v < 4; v++) {
            ct_vertex* o = &out[i * 4u + v];
            o->x = (v & 1u) ? q[i].x1 : q[i].x0;
            o->y = (v & 2u) ? q[i].y0 : q[i].y1;
            o->z = q[i].z;
            memcpy(o->color, q[i].c, 4);
        }
}

static int ct_quad(rsx_vk_cmd* c, const rsx_vk_pso* pso, const rsx_vk_gfx_bind* bind,
                   uint32_t quad, int counter_clockwise)
{
    rsx_vk_cmd_pipeline(c, pso);
    if (rsx_vk_cmd_bindings(c, bind))
        return -1;
    return rsx_vk_cmd_draw_indexed(c, 6, counter_clockwise ? 9u : 3u, (int32_t)(quad * 4u));
}

static rsx_vk_buf_bind ct_bind_slice(const rsx_vk_slice* s)
{
    const rsx_vk_buf_bind b = { s->buffer, s->offset, s->size };
    return b;
}

static int ct_frame(rsx_vk_cmd* c, ct_test* t, uint32_t frame)
{
    /* Three unused indices first: the draws use a start index and a base vertex. */
    static const uint16_t indices[15] = { 0, 0, 0,  0, 1, 2, 2, 1, 3,  0, 2, 1, 1, 2, 3 };
    static const float clear[4] = { 16.0f / 255.0f, 32.0f / 255.0f, 48.0f / 255.0f, 1.0f };
    static const float blue[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    static const float factor[4] = { 10.0f / 255.0f, 20.0f / 255.0f, 30.0f / 255.0f, 1.0f };
    static const float stay[4] = { 0, 0, 0, 0 }, moved[4] = { 1, 0, 0, 0 }, white[4] = { 1, 1, 1, 1 };
    const D3D12_VIEWPORT view = { 0, 0, (float)CT_SIZE, (float)CT_SIZE, 0, 1 };
    const D3D12_RECT all = { 0, 0, 64, 64 };
    const D3D12_RECT top = { 0, 0, 64, 32 };
    const D3D12_RECT band = { 0, 32, 64, 48 };
    const D3D12_RECT corner = { 56, 56, 64, 64 };
    ct_vertex vertices[CT_QUADS * 4u];
    uint8_t t8[3];
    rsx_vk_slice vb, ib, s_stay, s_moved, s_tint, s_white;

    ct_vertices(vertices);
    ct_tint(frame, t8);
    const float tint[4] = { t8[0] / 255.0f, t8[1] / 255.0f, t8[2] / 255.0f, 1.0f };

    if (rsx_vk_cmd_begin(c))
        return -1;
    const VkDeviceSize ua = rsx_vk_bind_ubo_align(c->bind);
    if (rsx_vk_cmd_upload(c, vertices, sizeof vertices, 4, &vb) ||
        rsx_vk_cmd_upload(c, indices, sizeof indices, 4, &ib) ||
        rsx_vk_cmd_upload(c, stay, sizeof stay, ua, &s_stay) ||
        rsx_vk_cmd_upload(c, moved, sizeof moved, ua, &s_moved) ||
        rsx_vk_cmd_upload(c, tint, sizeof tint, ua, &s_tint) ||
        rsx_vk_cmd_upload(c, white, sizeof white, ua, &s_white))
        return -1;

    rsx_vk_gfx_bind b, b_moved, b_white;
    memset(&b, 0, sizeof b);
    b.vs_cb0 = ct_bind_slice(&s_stay);
    b.ps_cb1 = ct_bind_slice(&s_tint);
    b_moved = b;
    b_moved.vs_cb0 = ct_bind_slice(&s_moved);
    b_white = b;
    b_white.ps_cb1 = ct_bind_slice(&s_white);

    rsx_vk_surface* targets[1] = { &t->color };
    rsx_vk_cmd_targets(c, 1, targets, &t->depth);
    rsx_vk_cmd_clear_color(c, &t->color, clear, NULL);
    rsx_vk_cmd_clear_depth(c, &t->depth, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                           1.0f, 0, NULL);
    rsx_vk_cmd_set_viewport(c, &view);
    rsx_vk_cmd_set_scissor(c, &all);
    rsx_vk_cmd_vertex_buffer(c, 0, &vb, (uint32_t)sizeof(ct_vertex));
    rsx_vk_cmd_index_buffer(c, &ib, VK_INDEX_TYPE_UINT16);

    int bad = 0;
    rsx_vk_cmd_set_stencil_ref(c, 1);
    bad |= ct_quad(c, &t->pso[CT_DEPTH], &b, 0, 0);
    rsx_vk_cmd_set_stencil_ref(c, 2);
    bad |= ct_quad(c, &t->pso[CT_DEPTH], &b, 1, 0);        /* rejected on the left by depth */
    rsx_vk_cmd_set_stencil_ref(c, 1);
    rsx_vk_cmd_set_scissor(c, &top);
    bad |= ct_quad(c, &t->pso[CT_STENCIL], &b, 2, 0);
    rsx_vk_cmd_set_scissor(c, &all);
    bad |= ct_quad(c, &t->pso[CT_CULL], &b_moved, 3, 0);   /* clockwise: the front */
    bad |= ct_quad(c, &t->pso[CT_CULL], &b, 4, 1);         /* counter-clockwise: culled */
    if (t->bounds) {
        rsx_vk_cmd_set_depth_bounds(c, 0.5f, 1.0f);
        rsx_vk_cmd_set_scissor(c, &band);
        bad |= ct_quad(c, &t->pso[CT_BOUNDS], &b, 5, 0);
        rsx_vk_cmd_set_scissor(c, &all);
    }
    rsx_vk_cmd_set_blend_factor(c, factor);
    bad |= ct_quad(c, &t->pso[CT_BLEND], &b_white, 6, 0);
    rsx_vk_cmd_clear_color(c, &t->color, blue, &corner);   /* inside the rendering block */

    /* Sample the result into the second target. */
    rsx_vk_cmd_layout(c, &t->color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    targets[0] = &t->copy;
    rsx_vk_cmd_targets(c, 1, targets, NULL);
    b.ps_tex[0] = t->color.sampled;
    bad |= ct_quad(c, &t->pso[CT_COPY], &b, 4, 0);

    const VkDeviceSize at = (VkDeviceSize)frame * CT_FRAME_BYTES;
    bad |= rsx_vk_cmd_readback(c, &t->copy, VK_IMAGE_ASPECT_COLOR_BIT, &t->readback, at, CT_SIZE * 4u);
    bad |= rsx_vk_cmd_readback(c, &t->depth, VK_IMAGE_ASPECT_STENCIL_BIT, &t->readback,
                               at + CT_PIXELS * 4u, CT_SIZE);
    if (rsx_vk_cmd_submit(c))
        return -1;
    return bad ? -1 : 0;
}

static void ct_expect(uint32_t x, uint32_t y, const uint8_t t[3], int bounds,
                      uint8_t rgba[4], uint8_t* stencil)
{
    uint8_t r, g, b;
    if (x < 32) {
        *stencil = 1;
        if (y < 32) { r = 0; g = t[1]; b = 0; }           /* stencil equal, in the scissor */
        else        { r = t[0]; g = t[1]; b = t[2]; }     /* the quad behind was rejected */
    } else if (y < 60) {
        *stencil = 2;
        r = t[0]; g = 0; b = 0;
    } else {
        *stencil = 0;
        r = 16; g = 32; b = 48;                            /* the clear */
    }
    if (x >= 40 && x < 48 && y >= 8 && y < 16)  { r = t[0]; g = 0; b = t[2]; }
    if (bounds && x >= 32 && y >= 32 && y < 48) { r = 0; g = t[1]; b = t[2]; }
    if (x >= 48 && x < 56 && y >= 40 && y < 48) { r = 10; g = 20; b = 30; }
    if (x >= 56 && y >= 56)                     { r = 0; g = 0; b = 255; }
    rgba[0] = r;
    rgba[1] = g;
    rgba[2] = b;
    rgba[3] = 255;
}

static void ct_compare(const ct_test* t, uint32_t* wrong_pixels, uint32_t* wrong_stencil)
{
    *wrong_pixels = 0;
    *wrong_stencil = 0;
    for (uint32_t f = 0; f < CT_FRAMES; f++) {
        const uint8_t* px = (const uint8_t*)t->readback.mapped + (size_t)f * CT_FRAME_BYTES;
        const uint8_t* st = px + CT_PIXELS * 4u;
        uint8_t tint[3];
        ct_tint(f, tint);
        for (uint32_t y = 0; y < CT_SIZE; y++)
            for (uint32_t x = 0; x < CT_SIZE; x++) {
                const uint32_t i = y * CT_SIZE + x;
                const uint8_t* got = px + (size_t)i * 4u;
                uint8_t want[4], s;
                ct_expect(x, y, tint, t->bounds, want, &s);
                if (memcmp(got, want, 4) && !(*wrong_pixels)++)
                    VK_LOG("drawing test: first wrong pixel: frame %u at %u,%u is %u,%u,%u,%u, "
                           "expected %u,%u,%u,%u\n", f, x, y, got[0], got[1], got[2], got[3],
                           want[0], want[1], want[2], want[3]);
                if (st[i] != s && !(*wrong_stencil)++)
                    VK_LOG("drawing test: first wrong stencil: frame %u at %u,%u is %u, expected %u\n",
                           f, x, y, st[i], s);
            }
    }
}

int rsx_vk_cmd_test(rsx_vk_cmd* c, rsx_vk_pipelines* p)
{
    ct_shader vs = {0}, ps = {0}, copy = {0};
    ct_test t;
    int rc = -1;
    memset(&t, 0, sizeof t);
    if (!c || !c->vk || !p)
        return -1;
    t.bounds = c->vk->has_depth_bounds;
    const LONG errors_before = c->vk->validation_errors;

    if (ct_compile('V', ct_vs, &vs) || ct_compile('P', ct_ps, &ps) ||
        ct_compile('P', ct_ps_copy, &copy) ||
        rsx_vk_surface_make(c, DXGI_FORMAT_R8G8B8A8_UNORM, CT_SIZE, CT_SIZE, &t.color) ||
        rsx_vk_surface_make(c, DXGI_FORMAT_D24_UNORM_S8_UINT, CT_SIZE, CT_SIZE, &t.depth) ||
        rsx_vk_surface_make(c, DXGI_FORMAT_R8G8B8A8_UNORM, CT_SIZE, CT_SIZE, &t.copy) ||
        rsx_vk_buffer_make(c->mem, (VkDeviceSize)CT_FRAMES * CT_FRAME_BYTES,
                           VK_BUFFER_USAGE_TRANSFER_DST_BIT, RSX_VK_MEM_READBACK, &t.readback) ||
        ct_pipelines(p, &t, &vs, &ps, &copy))
        goto done;

    for (uint32_t i = 0; i < CT_FRAMES; i++)
        if (ct_frame(c, &t, i))
            goto done;
    if (rsx_vk_cmd_wait(c) || rsx_vk_buffer_invalidate(c->mem, &t.readback, 0, t.readback.size))
        goto done;

    uint32_t wrong_pixels, wrong_stencil;
    ct_compare(&t, &wrong_pixels, &wrong_stencil);
    const LONG errors = c->vk->validation_errors - errors_before;
    rc = (wrong_pixels || wrong_stencil || errors) ? -1 : 0;
    VK_LOG("drawing test: %u frames (%u in flight), depth bounds %s, %u wrong pixels of %u, "
           "%u wrong stencil bytes, %ld validation errors\n",
           CT_FRAMES, (unsigned)RSX_VK_FRAMES, t.bounds ? "tested" : "not available",
           wrong_pixels, CT_FRAMES * CT_PIXELS, wrong_stencil, (long)errors);
done:
    if (c->recording)
        rsx_vk_cmd_submit(c);
    rsx_vk_cmd_wait(c);
    rsx_vk_surface_free(c, &t.color);
    rsx_vk_surface_free(c, &t.depth);
    rsx_vk_surface_free(c, &t.copy);
    rsx_vk_buffer_free(c->mem, &t.readback);
    free(vs.code);
    free(ps.code);
    free(copy.code);
    VK_LOG("drawing test: %s\n", rc ? "FAILED" : "PASSED");
    fflush(stderr);
    return rc;
}
