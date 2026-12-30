/*
 * ps3recomp - start-up test of rsx_vk_dx_list.c, run from rsx_vk_dx_test.c.
 * Uses only the DirectX 12 interface: texture uploads and copies, clears,
 * indexed and plain draws, scissor, depth, stencil, blend factor, depth bounds,
 * a dispatch, a list reset, and every pixel and stencil byte read back.
 */
#include "rsx_vk_dx_int.h"

#define T_SIDE  32u
#define T_PITCH 256u
/* in the upload buffer */
#define U_CB    0u       /* six colours, 256 bytes each */
#define U_TEX   1536u
#define U_VB    2560u
#define U_IB    3072u
#define U_SIZE  4096u
/* in the readback buffer */
#define R_COLOR   0u
#define R_STENCIL (T_PITCH * T_SIDE)
#define R_WORDS   (T_PITCH * T_SIDE * 2u)
#define R_QUERIES (R_WORDS + 64u)   /* 3 occlusion counts, 2 timestamps */
#define R_SIZE    (R_WORDS + 256u)

#define CHECK(x) do { if (!(x)) { DX_LOG("list test: failed at line %d: %s\n", __LINE__, #x); \
    bad = 1; goto done; } } while (0)

static const char T_VS[] =
    "float4 main(float3 p : POSITION) : SV_Position { return float4(p, 1.0); }\n";
static const char T_PS[] =
    "cbuffer C : register(b0) { float4 tint; };\n"
    "Texture2D<float4> tex : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "float4 main() : SV_Target { return tint * tex.SampleLevel(smp, float2(0.25, 0.75), 0.0); }\n";
static const char T_CS[] =
    "cbuffer K : register(b0) { uint4 k; };\n"
    "RWByteAddressBuffer dst : register(u0);\n"
    "[numthreads(1, 1, 1)]\n"
    "void main() { dst.Store4(0, k * 2u); }\n";

static const float T_VERTS[22][3] = {
    /* 0: never drawn, the base vertex must skip them */
    { -1, -1, 0 }, { 1, -1, 0 }, { -1, 1, 0 }, { 1, 1, 0 },
    /* 4: left half */
    { -1, -1, 0.5f }, { 0, -1, 0.5f }, { -1, 1, 0.5f }, { 0, 1, 0.5f },
    /* 8: upper half */
    { -1, 0, 0.75f }, { 1, 0, 0.75f }, { -1, 1, 0.75f }, { 1, 1, 0.75f },
    /* 12: everything */
    { -1, -1, 0.25f }, { 1, -1, 0.25f }, { -1, 1, 0.25f }, { 1, 1, 0.25f },
    /* 16: lower right corner, two triangles without indices */
    { 0.5f, -1, 0.25f }, { 1, -1, 0.25f }, { 0.5f, -0.5f, 0.25f },
    { 0.5f, -0.5f, 0.25f }, { 1, -1, 0.25f }, { 1, -0.5f, 0.25f },
};
/* The first six must be skipped by the start index. */
static const uint16_t T_INDICES[12] = { 9, 9, 9, 9, 9, 9, 0, 1, 2, 2, 1, 3 };
static const float T_COLORS[6][4] = {
    { 1, 0, 0, 1 }, { 1, 1, 0, 1 }, { 1, 0, 1, 1 }, { 0, 1, 0, 1 }, { 0, 1, 1, 1 }, { 0.2f, 0.4f, 0.6f, 1 },
};

static void t_expect(uint32_t x, uint32_t y, int bounds, uint8_t* rgba, uint8_t* stencil)
{
    uint8_t r = 0, g = 0, b = 0;
    if (x < 16u) {   /* red, plus 102 of green where stencil is 5; magenta in the scissor box */
        r = 255; g = 102;
        if (x >= 2u && x < 6u && y >= 18u && y < 22u)
            b = 255;
        *stencil = 5;
    } else if (y < 16u) {
        if (bounds) { r = 51; g = 102; b = 153; }
        else        { r = 255; g = 255; }
        *stencil = 9;
    } else if (x < 24u) {
        g = 255;   /* the clear of a rectangle */
        *stencil = 0;
    } else if (y < 24u) {
        b = 255;   /* the full clear */
        *stencil = 0;
    } else {
        g = 255; b = 255;
        *stencil = 9;
    }
    rgba[0] = r; rgba[1] = g; rgba[2] = b; rgba[3] = 255;
}

static ID3DBlob* t_compile(const char* src, const char* target)
{
    ID3DBlob* code = NULL;
    ID3DBlob* why = NULL;
    const HRESULT hr = rsx_vk_dx_d3dcompile(src, strlen(src), "list_test", NULL, NULL, "main", target,
                                            0, 0, &code, &why);
    if (why) {
        DX_LOG("list test: %s\n", (const char*)why->lpVtbl->GetBufferPointer(why));
        why->lpVtbl->Release(why);
    }
    return SUCCEEDED(hr) ? code : NULL;
}

static ID3D12RootSignature* t_root(ID3D12Device* dev, const D3D12_ROOT_SIGNATURE_DESC* d)
{
    ID3DBlob* blob = NULL;
    ID3DBlob* why = NULL;
    ID3D12RootSignature* r = NULL;
    if (SUCCEEDED(D3D12SerializeRootSignature(d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &why)) &&
        FAILED(dev->lpVtbl->CreateRootSignature(dev, 0, blob->lpVtbl->GetBufferPointer(blob),
            blob->lpVtbl->GetBufferSize(blob), &IID_ID3D12RootSignature, (void**)&r)))
        r = NULL;
    if (why)
        why->lpVtbl->Release(why);
    if (blob)
        blob->lpVtbl->Release(blob);
    return r;
}

enum { P_SOLID, P_ADD, P_BOUNDS, P_CS, P_COUNT };

static ID3D12PipelineState* t_graphics(ID3D12Device* dev, ID3D12RootSignature* rs, ID3DBlob* vs,
                                       ID3DBlob* ps, int kind)
{
    static const D3D12_INPUT_ELEMENT_DESC position = {
        "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    ID3D12PipelineState* p = NULL;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = rs;
    pd.VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs);
    pd.VS.BytecodeLength = vs->lpVtbl->GetBufferSize(vs);
    pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps);
    pd.PS.BytecodeLength = ps->lpVtbl->GetBufferSize(ps);
    pd.InputLayout.pInputElementDescs = &position;
    pd.InputLayout.NumElements = 1;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
    pd.SampleMask = 0xFFFFFFFFu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    D3D12_DEPTH_STENCIL_DESC* d = &pd.DepthStencilState;
    d->DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    d->StencilReadMask = 0xFF;
    d->FrontFace.StencilFailOp = d->FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    d->FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
    d->FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
    if (kind == P_SOLID) {   /* depth less, stencil replaced */
        d->DepthEnable = TRUE;
        d->DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        d->StencilEnable = TRUE;
        d->StencilWriteMask = 0xFF;
        d->FrontFace.StencilPassOp = D3D12_STENCIL_OP_REPLACE;
        d->FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    } else if (kind == P_ADD) {   /* where the stencil equals the reference: source x factor alpha + target x factor colour */
        d->StencilEnable = TRUE;
        D3D12_RENDER_TARGET_BLEND_DESC* b = &pd.BlendState.RenderTarget[0];
        b->BlendEnable = TRUE;
        b->SrcBlend = D3D12_BLEND_ALPHA_FACTOR;
        b->DestBlend = D3D12_BLEND_BLEND_FACTOR;
        b->BlendOp = D3D12_BLEND_OP_ADD;
        b->SrcBlendAlpha = D3D12_BLEND_ZERO;
        b->DestBlendAlpha = D3D12_BLEND_ONE;
        b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    d->BackFace = d->FrontFace;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    pd.SampleDesc.Count = 1;
    rsx_vk_dx_depth_bounds_next(kind == P_BOUNDS);
    if (FAILED(dev->lpVtbl->CreateGraphicsPipelineState(dev, &pd, &IID_ID3D12PipelineState, (void**)&p)))
        return NULL;
    return p;
}

static ID3D12Resource* t_make(ID3D12Device* dev, D3D12_HEAP_TYPE heap, DXGI_FORMAT format,
                              UINT64 width, UINT height, D3D12_RESOURCE_FLAGS flags)
{
    const int buffer = format == DXGI_FORMAT_UNKNOWN;
    const D3D12_HEAP_PROPERTIES hp = { .Type = heap };
    const D3D12_RESOURCE_DESC rd = {
        .Dimension = buffer ? D3D12_RESOURCE_DIMENSION_BUFFER : D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = width, .Height = height, .DepthOrArraySize = 1, .MipLevels = 1, .Format = format,
        .SampleDesc = { 1, 0 }, .Flags = flags,
        .Layout = buffer ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN,
    };
    ID3D12Resource* r = NULL;
    if (FAILED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void**)&r)))
        return NULL;
    return r;
}

static void t_transition(ID3D12GraphicsCommandList* list)
{
    const D3D12_RESOURCE_BARRIER b = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV };
    list->lpVtbl->ResourceBarrier(list, 1, &b);
}

static int t_run(ID3D12CommandQueue* queue, ID3D12Fence* fence, HANDLE event,
                 ID3D12GraphicsCommandList* list, UINT64 value)
{
    ID3D12CommandList* one = (ID3D12CommandList*)list;
    queue->lpVtbl->ExecuteCommandLists(queue, 1, &one);
    return SUCCEEDED(queue->lpVtbl->Signal(queue, fence, value)) &&
           SUCCEEDED(fence->lpVtbl->SetEventOnCompletion(fence, value, event)) &&
           WaitForSingleObject(event, 10000) == WAIT_OBJECT_0;
}

int dx_list_test(ID3D12Device* dev)
{
    enum { R_UP, R_RB, R_TEXA, R_TEXB, R_RT, R_DS, R_UAV, R_COPY, R_COUNT };
    enum { H_VIEW, H_RTV, H_DSV, H_COUNT };
    int bad = 0;
    const unsigned long long skipped = dx.draws_skipped, drawn = dx.draws;
    const int bounds = dx.vk->has_depth_bounds != 0;
    ID3D12CommandQueue* queue = NULL;
    ID3D12Fence* fence = NULL;
    ID3D12CommandAllocator* alloc = NULL;
    ID3D12GraphicsCommandList* list = NULL;
    ID3D12GraphicsCommandList1* list1 = NULL;
    ID3D12Resource* res[R_COUNT] = {0};
    ID3D12DescriptorHeap* heaps[H_COUNT] = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE cpu[H_COUNT];
    ID3D12RootSignature* rs[2] = {0};   /* graphics, compute */
    ID3D12PipelineState* pso[P_COUNT] = {0};
    ID3DBlob* vs = NULL;
    ID3DBlob* ps = NULL;
    ID3DBlob* cs = NULL;
    ID3D12QueryHeap* qh[2] = {0};       /* occlusion, timestamps */
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);

    const D3D12_COMMAND_QUEUE_DESC qd = {0};
    CHECK(event);
    for (int i = 0; i < 2; i++) {
        const D3D12_QUERY_HEAP_DESC hd = {
            .Type = i ? D3D12_QUERY_HEAP_TYPE_TIMESTAMP : D3D12_QUERY_HEAP_TYPE_OCCLUSION, .Count = 3 };
        CHECK(SUCCEEDED(dev->lpVtbl->CreateQueryHeap(dev, &hd, &IID_ID3D12QueryHeap, (void**)&qh[i])));
    }
    CHECK(SUCCEEDED(dev->lpVtbl->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void**)&queue)));
    CHECK(SUCCEEDED(dev->lpVtbl->CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&fence)));
    CHECK(SUCCEEDED(dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                        &IID_ID3D12CommandAllocator, (void**)&alloc)));

    vs = t_compile(T_VS, "vs_5_0");
    ps = t_compile(T_PS, "ps_5_0");
    cs = t_compile(T_CS, "cs_5_0");
    CHECK(vs && ps && cs);
    {
        static const D3D12_DESCRIPTOR_RANGE srv = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        D3D12_ROOT_PARAMETER p[2];
        D3D12_STATIC_SAMPLER_DESC point;
        D3D12_ROOT_SIGNATURE_DESC d;
        memset(p, 0, sizeof p);
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable.NumDescriptorRanges = 1;
        p[1].DescriptorTable.pDescriptorRanges = &srv;
        p[0].ShaderVisibility = p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        memset(&point, 0, sizeof point);
        point.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        point.AddressU = point.AddressV = point.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        point.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        point.MaxLOD = D3D12_FLOAT32_MAX;
        point.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        memset(&d, 0, sizeof d);
        d.NumParameters = 2;
        d.pParameters = p;
        d.NumStaticSamplers = 1;
        d.pStaticSamplers = &point;
        d.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        rs[0] = t_root(dev, &d);
        memset(p, 0, sizeof p);
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants.Num32BitValues = 4;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        memset(&d, 0, sizeof d);
        d.NumParameters = 2;
        d.pParameters = p;
        rs[1] = t_root(dev, &d);
        CHECK(rs[0] && rs[1]);
    }
    pso[P_SOLID] = t_graphics(dev, rs[0], vs, ps, P_SOLID);
    pso[P_ADD] = t_graphics(dev, rs[0], vs, ps, P_ADD);
    pso[P_BOUNDS] = t_graphics(dev, rs[0], vs, ps, P_BOUNDS);
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd;
        memset(&pd, 0, sizeof pd);
        pd.pRootSignature = rs[1];
        pd.CS.pShaderBytecode = cs->lpVtbl->GetBufferPointer(cs);
        pd.CS.BytecodeLength = cs->lpVtbl->GetBufferSize(cs);
        if (FAILED(dev->lpVtbl->CreateComputePipelineState(dev, &pd, &IID_ID3D12PipelineState,
                                                            (void**)&pso[P_CS])))
            pso[P_CS] = NULL;
    }
    for (int i = 0; i < P_COUNT; i++)
        CHECK(pso[i]);

    res[R_UP] = t_make(dev, D3D12_HEAP_TYPE_UPLOAD, DXGI_FORMAT_UNKNOWN, U_SIZE, 1, D3D12_RESOURCE_FLAG_NONE);
    res[R_RB] = t_make(dev, D3D12_HEAP_TYPE_READBACK, DXGI_FORMAT_UNKNOWN, R_SIZE, 1, D3D12_RESOURCE_FLAG_NONE);
    res[R_TEXA] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, D3D12_RESOURCE_FLAG_NONE);
    res[R_TEXB] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_R8G8B8A8_UNORM, 2, 2, D3D12_RESOURCE_FLAG_NONE);
    res[R_RT] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_R8G8B8A8_UNORM, T_SIDE, T_SIDE,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    res[R_DS] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_R32G8X24_TYPELESS, T_SIDE, T_SIDE,
                       D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    res[R_UAV] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_UNKNOWN, 256, 1,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    res[R_COPY] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_UNKNOWN, 256, 1, D3D12_RESOURCE_FLAG_NONE);
    for (int i = 0; i < R_COUNT; i++)
        CHECK(res[i]);
    {
        static const D3D12_DESCRIPTOR_HEAP_TYPE types[H_COUNT] = {
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
            D3D12_DESCRIPTOR_HEAP_TYPE_DSV };
        for (int i = 0; i < H_COUNT; i++) {
            const D3D12_DESCRIPTOR_HEAP_DESC hd = { .Type = types[i], .NumDescriptors = 4 };
            CHECK(SUCCEEDED(dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap,
                                                              (void**)&heaps[i])));
            heaps[i]->lpVtbl->GetCPUDescriptorHandleForHeapStart(heaps[i], &cpu[i]);
        }
        dev->lpVtbl->CreateShaderResourceView(dev, res[R_TEXB], NULL, cpu[H_VIEW]);
        dev->lpVtbl->CreateRenderTargetView(dev, res[R_RT], NULL, cpu[H_RTV]);
        dev->lpVtbl->CreateDepthStencilView(dev, res[R_DS], NULL, cpu[H_DSV]);
    }
    {
        uint8_t* up = NULL;
        CHECK(SUCCEEDED(res[R_UP]->lpVtbl->Map(res[R_UP], 0, NULL, (void**)&up)) && up);
        for (int i = 0; i < 6; i++)
            memcpy(up + U_CB + 256u * (unsigned)i, T_COLORS[i], sizeof T_COLORS[i]);
        /* 4x4, black but for the texel (2,1) */
        for (uint32_t y = 0; y < 4u; y++)
            for (uint32_t x = 0; x < 4u; x++) {
                uint8_t* t = up + U_TEX + y * T_PITCH + x * 4u;
                t[0] = t[1] = t[2] = x == 2u && y == 1u ? 255 : 0;
                t[3] = 255;
            }
        memcpy(up + U_VB, T_VERTS, sizeof T_VERTS);
        memcpy(up + U_IB, T_INDICES, sizeof T_INDICES);
        res[R_UP]->lpVtbl->Unmap(res[R_UP], 0, NULL);
    }

    CHECK(SUCCEEDED(dev->lpVtbl->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL,
                                                   &IID_ID3D12GraphicsCommandList, (void**)&list)));
    CHECK(SUCCEEDED(list->lpVtbl->QueryInterface(list, &IID_ID3D12GraphicsCommandList1, (void**)&list1)));
    {
        const D3D12_GPU_VIRTUAL_ADDRESS up = res[R_UP]->lpVtbl->GetGPUVirtualAddress(res[R_UP]);
        D3D12_TEXTURE_COPY_LOCATION from, to;

        /* upload to A, then a box of A to B: A(2,1) becomes B(0,1) */
        memset(&from, 0, sizeof from);
        from.pResource = res[R_UP];
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint.Offset = U_TEX;
        from.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        from.PlacedFootprint.Footprint.Width = 4;
        from.PlacedFootprint.Footprint.Height = 4;
        from.PlacedFootprint.Footprint.Depth = 1;
        from.PlacedFootprint.Footprint.RowPitch = T_PITCH;
        memset(&to, 0, sizeof to);
        to.pResource = res[R_TEXA];
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->lpVtbl->CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
        t_transition(list);
        from = to;
        to.pResource = res[R_TEXB];
        const D3D12_BOX box = { 2, 0, 0, 4, 2, 1 };
        list->lpVtbl->CopyTextureRegion(list, &to, 0, 0, 0, &from, &box);
        t_transition(list);

        const float blue[4] = { 0.0f, 0.0f, 1.0f, 1.0f }, green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
        const D3D12_RECT part = { 16, 16, 24, 32 };
        list->lpVtbl->OMSetRenderTargets(list, 1, &cpu[H_RTV], FALSE, &cpu[H_DSV]);
        list->lpVtbl->ClearRenderTargetView(list, cpu[H_RTV], blue, 0, NULL);
        list->lpVtbl->ClearRenderTargetView(list, cpu[H_RTV], green, 1, &part);
        list->lpVtbl->ClearDepthStencilView(list, cpu[H_DSV], D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
                                            1.0f, 0, 0, NULL);

        D3D12_GPU_DESCRIPTOR_HANDLE table;
        heaps[H_VIEW]->lpVtbl->GetGPUDescriptorHandleForHeapStart(heaps[H_VIEW], &table);
        const D3D12_VERTEX_BUFFER_VIEW vbv = { up + U_VB, sizeof T_VERTS, sizeof T_VERTS[0] };
        const D3D12_INDEX_BUFFER_VIEW ibv = { up + U_IB, sizeof T_INDICES, DXGI_FORMAT_R16_UINT };
        const D3D12_VIEWPORT view = { 0.0f, 0.0f, (float)T_SIDE, (float)T_SIDE, 0.0f, 1.0f };
        const D3D12_RECT whole = { 0, 0, (LONG)T_SIDE, (LONG)T_SIDE }, box4 = { 2, 18, 6, 22 };
        list->lpVtbl->SetGraphicsRootSignature(list, rs[0]);
        list->lpVtbl->SetDescriptorHeaps(list, 1, &heaps[H_VIEW]);
        list->lpVtbl->SetGraphicsRootDescriptorTable(list, 1, table);
        list->lpVtbl->IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->lpVtbl->IASetVertexBuffers(list, 0, 1, &vbv);
        list->lpVtbl->IASetIndexBuffer(list, &ibv);
        list->lpVtbl->RSSetViewports(list, 1, &view);
        list->lpVtbl->RSSetScissorRects(list, 1, &whole);
        list->lpVtbl->SetPipelineState(list, pso[P_SOLID]);
#define T_COLOR(i) list->lpVtbl->SetGraphicsRootConstantBufferView(list, 0, up + U_CB + 256u * (i))
        /* A: left half, red */
        list->lpVtbl->OMSetStencilRef(list, 5);
        T_COLOR(0u);
        list->lpVtbl->EndQuery(list, qh[1], D3D12_QUERY_TYPE_TIMESTAMP, 0);
        list->lpVtbl->BeginQuery(list, qh[0], D3D12_QUERY_TYPE_OCCLUSION, 0);
        list->lpVtbl->DrawIndexedInstanced(list, 6, 1, 6, 4, 0);
        list->lpVtbl->EndQuery(list, qh[0], D3D12_QUERY_TYPE_OCCLUSION, 0);
        /* B: upper half, yellow; the depth test rejects it on the left */
        list->lpVtbl->OMSetStencilRef(list, 9);
        T_COLOR(1u);
        list->lpVtbl->BeginQuery(list, qh[0], D3D12_QUERY_TYPE_OCCLUSION, 1);
        list->lpVtbl->DrawIndexedInstanced(list, 6, 1, 6, 8, 0);
        list->lpVtbl->EndQuery(list, qh[0], D3D12_QUERY_TYPE_OCCLUSION, 1);
        list->lpVtbl->EndQuery(list, qh[1], D3D12_QUERY_TYPE_TIMESTAMP, 1);
        /* C: everything, magenta, cut to a small box */
        list->lpVtbl->OMSetStencilRef(list, 5);
        T_COLOR(2u);
        list->lpVtbl->RSSetScissorRects(list, 1, &box4);
        list->lpVtbl->DrawIndexedInstanced(list, 6, 1, 6, 12, 0);
        list->lpVtbl->RSSetScissorRects(list, 1, &whole);
        /* E: the corner, cyan, without indices */
        list->lpVtbl->OMSetStencilRef(list, 9);
        T_COLOR(4u);
        list->lpVtbl->DrawInstanced(list, 6, 1, 16, 0);
        /* D: add green where the stencil is 5. Green is 0 if the source took the factor's colour */
        const float factor[4] = { 1.0f, 0.0f, 1.0f, 0.4f };
        list->lpVtbl->SetPipelineState(list, pso[P_ADD]);
        list->lpVtbl->OMSetBlendFactor(list, factor);
        list->lpVtbl->OMSetStencilRef(list, 5);
        T_COLOR(3u);
        list->lpVtbl->DrawIndexedInstanced(list, 6, 1, 6, 12, 0);
        /* F: only where the stored depth is 0.7 to 0.8 */
        if (bounds) {
            list->lpVtbl->SetPipelineState(list, pso[P_BOUNDS]);
            list1->lpVtbl->OMSetDepthBounds(list1, 0.7f, 0.8f);
            T_COLOR(5u);
            list->lpVtbl->DrawIndexedInstanced(list, 6, 1, 6, 12, 0);
        }
#undef T_COLOR
        t_transition(list);

        /* the colour target and the stencil plane to the readback buffer */
        memset(&to, 0, sizeof to);
        to.pResource = res[R_RB];
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint.Offset = R_COLOR;
        to.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        to.PlacedFootprint.Footprint.Width = T_SIDE;
        to.PlacedFootprint.Footprint.Height = T_SIDE;
        to.PlacedFootprint.Footprint.Depth = 1;
        to.PlacedFootprint.Footprint.RowPitch = T_PITCH;
        memset(&from, 0, sizeof from);
        from.pResource = res[R_RT];
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->lpVtbl->CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
        to.PlacedFootprint.Offset = R_STENCIL;
        to.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8_TYPELESS;
        from.pResource = res[R_DS];
        from.SubresourceIndex = 1;
        list->lpVtbl->CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
        /* the third occlusion query never ran: it must read as 0 and not hang */
        list->lpVtbl->ResolveQueryData(list, qh[0], D3D12_QUERY_TYPE_OCCLUSION, 0, 3, res[R_RB], R_QUERIES);
        list->lpVtbl->ResolveQueryData(list, qh[1], D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, res[R_RB], R_QUERIES + 24u);
    }
    CHECK(SUCCEEDED(list->lpVtbl->Close(list)));
    CHECK(t_run(queue, fence, event, list, 1));

    /* the same list and allocator again: a dispatch and two buffer copies */
    CHECK(SUCCEEDED(alloc->lpVtbl->Reset(alloc)));
    CHECK(SUCCEEDED(list->lpVtbl->Reset(list, alloc, pso[P_CS])));
    {
        const uint32_t first[3] = { 1, 2, 3 };
        list->lpVtbl->SetComputeRootSignature(list, rs[1]);
        list->lpVtbl->SetComputeRoot32BitConstants(list, 0, 3, first, 0);
        list->lpVtbl->SetComputeRoot32BitConstant(list, 0, 4, 3);
        list->lpVtbl->SetComputeRootUnorderedAccessView(list, 1,
            res[R_UAV]->lpVtbl->GetGPUVirtualAddress(res[R_UAV]));
        list->lpVtbl->Dispatch(list, 1, 1, 1);
        t_transition(list);
        list->lpVtbl->CopyResource(list, res[R_COPY], res[R_UAV]);
        t_transition(list);
        list->lpVtbl->CopyBufferRegion(list, res[R_RB], R_WORDS, res[R_COPY], 0, 16);
    }
    CHECK(SUCCEEDED(list->lpVtbl->Close(list)));
    CHECK(t_run(queue, fence, event, list, 2));

    {
        const uint8_t* m = NULL;
        uint32_t wrong = 0, wrong_stencil = 0, words[4];
        CHECK(SUCCEEDED(res[R_RB]->lpVtbl->Map(res[R_RB], 0, NULL, (void**)&m)) && m);
        for (uint32_t y = 0; y < T_SIDE; y++)
            for (uint32_t x = 0; x < T_SIDE; x++) {
                uint8_t want[4], stencil = 0;
                const uint8_t* got = m + R_COLOR + y * T_PITCH + x * 4u;
                t_expect(x, y, bounds, want, &stencil);
                if (memcmp(got, want, 4)) {
                    if (!wrong)
                        DX_LOG("list test: pixel %u,%u is %u,%u,%u,%u, expected %u,%u,%u,%u\n", x, y,
                               got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
                    wrong++;
                }
                wrong_stencil += m[R_STENCIL + y * T_PITCH + x] != stencil;
            }
        memcpy(words, m + R_WORDS, sizeof words);
        uint64_t q[5];
        memcpy(q, m + R_QUERIES, sizeof q);
        res[R_RB]->lpVtbl->Unmap(res[R_RB], 0, NULL);
        DX_LOG("list test: %u wrong pixels of %u, %u wrong stencil bytes, compute %u %u %u %u, "
               "%llu draws, %llu skipped\n", wrong, T_SIDE * T_SIDE, wrong_stencil, words[0], words[1],
               words[2], words[3], dx.draws - drawn, dx.draws_skipped - skipped);
        DX_LOG("list test: occlusion counts %llu %llu %llu (expected 512 256 0, precise=%d), timestamps %s\n",
               (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2],
               dx.vk->has_precise_occlusion, q[3] && q[4] >= q[3] ? "in order" : "WRONG");
        CHECK(!wrong && !wrong_stencil);
        CHECK(dx.vk->has_precise_occlusion ? q[0] == 512u && q[1] == 256u : q[0] && q[1]);
        CHECK(!q[2] && q[3] && q[4] >= q[3]);
        CHECK(words[0] == 2u && words[1] == 4u && words[2] == 6u && words[3] == 8u);
        CHECK(dx.draws_skipped == skipped && dx.draws - drawn == (bounds ? 6u : 5u));
    }

done:
    if (list1)
        list1->lpVtbl->Release(list1);
    if (list)
        list->lpVtbl->Release(list);
    for (int i = 0; i < 2; i++)
        if (qh[i])
            qh[i]->lpVtbl->Release(qh[i]);
    for (int i = 0; i < R_COUNT; i++)
        if (res[i])
            res[i]->lpVtbl->Release(res[i]);
    for (int i = 0; i < H_COUNT; i++)
        if (heaps[i])
            heaps[i]->lpVtbl->Release(heaps[i]);
    for (int i = 0; i < P_COUNT; i++)
        if (pso[i])
            pso[i]->lpVtbl->Release(pso[i]);
    for (int i = 0; i < 2; i++)
        if (rs[i])
            rs[i]->lpVtbl->Release(rs[i]);
    if (vs)
        vs->lpVtbl->Release(vs);
    if (ps)
        ps->lpVtbl->Release(ps);
    if (cs)
        cs->lpVtbl->Release(cs);
    if (alloc)
        alloc->lpVtbl->Release(alloc);
    if (fence)
        fence->lpVtbl->Release(fence);
    if (queue)
        queue->lpVtbl->Release(queue);
    if (event)
        CloseHandle(event);
    DX_LOG("list test (command lists, copies, clears, draws, dispatch, submit) %s\n", bad ? "FAILED" : "PASSED");
    fflush(stderr);
    return bad ? -1 : 0;
}
