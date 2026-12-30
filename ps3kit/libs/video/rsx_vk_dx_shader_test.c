/*
 * ps3recomp - start-up test of rsx_vk_dx_shader.c, run from rsx_vk_dx_test.c.
 * Compiles HLSL, makes root signatures and pipelines, binds descriptors, then
 * dispatches and draws (with the depth bounds test) and compares every result.
 */
#include "rsx_vk_dx_int.h"

#define T_SIDE 16u

#define CHECK(x) do { if (!(x)) { DX_LOG("shader test: failed at line %d: %s\n", __LINE__, #x); \
    bad = 1; goto done; } } while (0)

/* Every kind of binding: root constants, root CBV, SRV and UAV, a table with a
 * texture, an empty slot, a raw buffer and a storage image, a static sampler. */
static const char T_CS[] =
    "cbuffer A : register(b0) { uint4 k; };\n"
    "cbuffer B : register(b1) { uint4 m; };\n"
    "ByteAddressBuffer src : register(t0);\n"
    "Texture2D<float4> tex : register(t1);\n"
    "Texture2D<float4> empty : register(t2);\n"
    "ByteAddressBuffer in_table : register(t3);\n"
    "SamplerState smp : register(s0);\n"
    "RWByteAddressBuffer dst : register(u0);\n"
    "#ifdef __spirv__\n[[vk::image_format(\"r32f\")]]\n#endif\n"
    "RWTexture2D<float> img : register(u1);\n"
    "[numthreads(1, 1, 1)]\n"
    "void main() {\n"
    "    float2 at = float2(0.5, 0.5);\n"
    "    dst.Store4(0, uint4(k.x, m.x, src.Load(0), in_table.Load(0)));\n"
    "    dst.Store2(16, uint2((uint)round(tex.SampleLevel(smp, at, 0.0).r * 255.0),\n"
    "                         (uint)round(empty.SampleLevel(smp, at, 0.0).r * 255.0)));\n"
    "    img[uint2(0, 0)] = (float)k.y;\n"
    "}\n";
static const char T_VS[] =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "    float2 p = float2((id << 1) & 2, id & 2);\n"
    "    return float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "}\n";
static const char T_PS[] =
    "cbuffer C : register(b0) { float4 tint; };\n"
    "Texture2D<float4> tex : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "float4 main() : SV_Target {\n"
    "    return float4(tex.SampleLevel(smp, float2(0.5, 0.5), 0.0).r, tint.g, tint.b, 1.0);\n"
    "}\n";
static const char T_BAD[] = "float4 main() : SV_Target { return nope; }\n";

static ID3DBlob* t_compile(const char* src, const char* target)
{
    ID3DBlob* code = NULL;
    ID3DBlob* why = NULL;
    const HRESULT hr = rsx_vk_dx_d3dcompile(src, strlen(src), "shader_test", NULL, NULL, "main", target,
                                            0, 0, &code, &why);
    if (why) {
        DX_LOG("shader test: %s\n", (const char*)why->lpVtbl->GetBufferPointer(why));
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

static ID3D12PipelineState* t_compute(ID3D12Device* dev, ID3D12RootSignature* rs, ID3DBlob* cs)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd;
    ID3D12PipelineState* p = NULL;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = rs;
    pd.CS.pShaderBytecode = cs->lpVtbl->GetBufferPointer(cs);
    pd.CS.BytecodeLength = cs->lpVtbl->GetBufferSize(cs);
    if (FAILED(dev->lpVtbl->CreateComputePipelineState(dev, &pd, &IID_ID3D12PipelineState, (void**)&p)))
        return NULL;
    return p;
}

static ID3D12PipelineState* t_graphics(ID3D12Device* dev, ID3D12RootSignature* rs, ID3DBlob* vs,
                                       ID3DBlob* ps, int bounds)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    ID3D12PipelineState* p = NULL;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = rs;
    pd.VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs);
    pd.VS.BytecodeLength = vs->lpVtbl->GetBufferSize(vs);
    pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps);
    pd.PS.BytecodeLength = ps->lpVtbl->GetBufferSize(ps);
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
    pd.SampleMask = 0xFFFFFFFFu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pd.SampleDesc.Count = 1;
    rsx_vk_dx_depth_bounds_next(bounds);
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

static void t_barrier(VkCommandBuffer cmd)
{
    const VkMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT,
    };
    const VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b };
    dx.vk->fn.vkCmdPipelineBarrier2(cmd, &dep);
}

int dx_shader_test(ID3D12Device* dev)
{
    enum { R_UP, R_RB, R_TEX, R_UAV, R_IMG, R_RT, R_DS, R_COUNT };
    enum { H_VIEW, H_SMP, H_RTV, H_DSV, H_COUNT };
    enum { P_CS, P_CS_AGAIN, P_CS_OTHER, P_GFX, P_BOUNDS, P_COUNT };
    static dx_arg cargs[DX_MAX_PARAMS], gargs[DX_MAX_PARAMS];
    int bad = 0;
    rsx_vk_device* vk = dx.vk;
    ID3D12Resource* res[R_COUNT] = {0};
    ID3D12DescriptorHeap* heaps[H_COUNT] = {0};
    dx_desc* slot[H_COUNT] = {0};
    ID3D12RootSignature* rs[3] = {0};   /* compute, compute with another sampler, graphics */
    ID3D12PipelineState* pso[P_COUNT] = {0};
    ID3D12CommandAllocator* alloc = NULL;
    ID3DBlob* cs = NULL;
    ID3DBlob* vs = NULL;
    ID3DBlob* ps = NULL;
    ID3DBlob* why = NULL;

    /* shaders: three that work and one that must not */
    cs = t_compile(T_CS, "cs_5_0");
    vs = t_compile(T_VS, "vs_5_0");
    ps = t_compile(T_PS, "ps_5_0");
    CHECK(cs && vs && ps);
    {
        ID3DBlob* code = NULL;
        CHECK(FAILED(rsx_vk_dx_d3dcompile(T_BAD, strlen(T_BAD), "bad", NULL, NULL, "main", "ps_5_0",
                                          0, 0, &code, &why)));
        CHECK(!code && why);
    }

    /* root signatures */
    {
        static const D3D12_DESCRIPTOR_RANGE cr[2] = {
            { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 1, 0, 0 },
            { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND },
        };
        static const D3D12_DESCRIPTOR_RANGE tr = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        static const D3D12_DESCRIPTOR_RANGE sr = { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0 };
        D3D12_ROOT_PARAMETER cp[5], gp[3];
        D3D12_STATIC_SAMPLER_DESC fixed;
        D3D12_ROOT_SIGNATURE_DESC d;
        memset(cp, 0, sizeof cp);
        cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        cp[0].Constants.Num32BitValues = 4;
        cp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        cp[1].Descriptor.ShaderRegister = 1;
        cp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        cp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        cp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        cp[4].DescriptorTable.NumDescriptorRanges = 2;
        cp[4].DescriptorTable.pDescriptorRanges = cr;
        memset(&fixed, 0, sizeof fixed);
        fixed.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        fixed.AddressU = fixed.AddressV = fixed.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        fixed.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        fixed.MaxLOD = D3D12_FLOAT32_MAX;
        memset(&d, 0, sizeof d);
        d.NumParameters = 5;
        d.pParameters = cp;
        d.NumStaticSamplers = 1;
        d.pStaticSamplers = &fixed;
        rs[0] = t_root(dev, &d);
        fixed.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        rs[1] = t_root(dev, &d);
        memset(gp, 0, sizeof gp);
        gp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        gp[0].Constants.Num32BitValues = 4;
        gp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        gp[1].DescriptorTable.NumDescriptorRanges = 1;
        gp[1].DescriptorTable.pDescriptorRanges = &tr;
        gp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        gp[2].DescriptorTable.NumDescriptorRanges = 1;
        gp[2].DescriptorTable.pDescriptorRanges = &sr;
        for (int i = 0; i < 3; i++)
            gp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        memset(&d, 0, sizeof d);
        d.NumParameters = 3;
        d.pParameters = gp;
        rs[2] = t_root(dev, &d);
        CHECK(rs[0] && rs[1] && rs[2]);
    }

    /* pipelines: the same description gives the same one, another layout another */
    pso[P_CS] = t_compute(dev, rs[0], cs);
    pso[P_CS_AGAIN] = t_compute(dev, rs[0], cs);
    pso[P_CS_OTHER] = t_compute(dev, rs[1], cs);
    pso[P_GFX] = t_graphics(dev, rs[2], vs, ps, 0);
    pso[P_BOUNDS] = t_graphics(dev, rs[2], vs, ps, 1);
    for (int i = 0; i < P_COUNT; i++)
        CHECK(pso[i]);
    {
        const dx_pso* a = (const dx_pso*)pso[P_CS];
        const dx_pso* b = (const dx_pso*)pso[P_CS_AGAIN];
        const dx_pso* c = (const dx_pso*)pso[P_CS_OTHER];
        CHECK(a->vk.pipeline == b->vk.pipeline && a->layout == b->layout);
        CHECK(a->layout->id != c->layout->id && a->vk.pipeline != c->vk.pipeline);
        CHECK(((const dx_pso*)pso[P_BOUNDS])->vk.depth_bounds == (vk->has_depth_bounds != 0));
        CHECK(!((const dx_pso*)pso[P_GFX])->vk.depth_bounds);
    }

    /* resources and descriptors */
    res[R_UP] = t_make(dev, D3D12_HEAP_TYPE_UPLOAD, DXGI_FORMAT_UNKNOWN, 1024, 1, D3D12_RESOURCE_FLAG_NONE);
    res[R_RB] = t_make(dev, D3D12_HEAP_TYPE_READBACK, DXGI_FORMAT_UNKNOWN, 256, 1, D3D12_RESOURCE_FLAG_NONE);
    res[R_TEX] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_R8G8B8A8_UNORM, T_SIDE, T_SIDE,
                        D3D12_RESOURCE_FLAG_NONE);
    res[R_UAV] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_UNKNOWN, 256, 1,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    res[R_IMG] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_R32_FLOAT, T_SIDE, T_SIDE,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    res[R_RT] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_R8G8B8A8_UNORM, T_SIDE, T_SIDE,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    res[R_DS] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, DXGI_FORMAT_D32_FLOAT, T_SIDE, T_SIDE,
                       D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    for (int i = 0; i < R_COUNT; i++)
        CHECK(res[i]);
    {
        static const D3D12_DESCRIPTOR_HEAP_TYPE types[H_COUNT] = {
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
            D3D12_DESCRIPTOR_HEAP_TYPE_RTV, D3D12_DESCRIPTOR_HEAP_TYPE_DSV };
        for (int i = 0; i < H_COUNT; i++) {
            const D3D12_DESCRIPTOR_HEAP_DESC hd = { .Type = types[i], .NumDescriptors = 8 };
            D3D12_CPU_DESCRIPTOR_HANDLE h;
            CHECK(SUCCEEDED(dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap,
                                                              (void**)&heaps[i])));
            heaps[i]->lpVtbl->GetCPUDescriptorHandleForHeapStart(heaps[i], &h);
            slot[i] = (dx_desc*)h.ptr;
        }
    }
    {
        /* views: t1 texture, t2 empty, t3 raw buffer, u1 image, graphics t0 */
        D3D12_CPU_DESCRIPTOR_HANDLE h;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd;
        D3D12_SAMPLER_DESC smp;
        h.ptr = (SIZE_T)&slot[H_VIEW][0];
        dev->lpVtbl->CreateShaderResourceView(dev, res[R_TEX], NULL, h);
        memset(&sd, 0, sizeof sd);
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        h.ptr = (SIZE_T)&slot[H_VIEW][1];
        dev->lpVtbl->CreateShaderResourceView(dev, NULL, &sd, h);
        memset(&sd, 0, sizeof sd);
        sd.Format = DXGI_FORMAT_R32_TYPELESS;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.FirstElement = 192;
        sd.Buffer.NumElements = 4;
        sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        h.ptr = (SIZE_T)&slot[H_VIEW][2];
        dev->lpVtbl->CreateShaderResourceView(dev, res[R_UP], &sd, h);
        h.ptr = (SIZE_T)&slot[H_VIEW][3];
        dev->lpVtbl->CreateUnorderedAccessView(dev, res[R_IMG], NULL, NULL, h);
        h.ptr = (SIZE_T)&slot[H_VIEW][4];
        dev->lpVtbl->CreateShaderResourceView(dev, res[R_TEX], NULL, h);
        memset(&smp, 0, sizeof smp);
        smp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp.MaxLOD = D3D12_FLOAT32_MAX;
        h.ptr = (SIZE_T)&slot[H_SMP][0];
        dev->lpVtbl->CreateSampler(dev, &smp, h);
        h.ptr = (SIZE_T)&slot[H_RTV][0];
        dev->lpVtbl->CreateRenderTargetView(dev, res[R_RT], NULL, h);
        h.ptr = (SIZE_T)&slot[H_DSV][0];
        dev->lpVtbl->CreateDepthStencilView(dev, res[R_DS], NULL, h);
        CHECK(slot[H_RTV][0].view && slot[H_DSV][0].view);
    }
    {
        uint8_t* up = NULL;
        const uint32_t cbv = 22, root_srv = 33, table_srv = 44;
        CHECK(SUCCEEDED(res[R_UP]->lpVtbl->Map(res[R_UP], 0, NULL, (void**)&up)) && up);
        memcpy(up + 256, &cbv, 4);
        memcpy(up + 512, &root_srv, 4);
        memcpy(up + 768, &table_srv, 4);
        res[R_UP]->lpVtbl->Unmap(res[R_UP], 0, NULL);
        memset(cargs, 0, sizeof cargs);
        cargs[0].n_const = 4;
        cargs[0].constants[0] = 11;
        cargs[0].constants[1] = 7;
        cargs[1].va = res[R_UP]->lpVtbl->GetGPUVirtualAddress(res[R_UP]) + 256;
        cargs[2].va = res[R_UP]->lpVtbl->GetGPUVirtualAddress(res[R_UP]) + 512;
        cargs[3].va = res[R_UAV]->lpVtbl->GetGPUVirtualAddress(res[R_UAV]);
        cargs[4].table = &slot[H_VIEW][0];
        const float tint[4] = { 0.0f, 0.4f, 0.6f, 0.0f };
        memset(gargs, 0, sizeof gargs);
        gargs[0].n_const = 4;
        memcpy(gargs[0].constants, tint, sizeof tint);
        gargs[1].table = &slot[H_VIEW][4];
        gargs[2].table = &slot[H_SMP][0];
    }

    /* one dispatch, two draws, and the results back */
    CHECK(SUCCEEDED(dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                        &IID_ID3D12CommandAllocator, (void**)&alloc)));
    {
        dx_alloc* a = (dx_alloc*)alloc;
        VkCommandBuffer cmd = dx_alloc_cmd(a);
        CHECK(cmd);
        const VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        const VkClearColorValue fill = { .float32 = { 0.2f, 0.0f, 0.0f, 1.0f } };
        vk->fn.vkCmdClearColorImage(cmd, ((dx_res*)res[R_TEX])->img.handle, VK_IMAGE_LAYOUT_GENERAL,
                                    &fill, 1, &all);
        t_barrier(cmd);

        const dx_pso* c = (const dx_pso*)pso[P_CS];
        vk->fn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c->vk.pipeline);
        CHECK(!dx_bind(a, cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c->layout, cargs));
        vk->fn.vkCmdDispatch(cmd, 1, 1, 1);

        const VkRenderingAttachmentInfo color = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = slot[H_RTV][0].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
        const VkRenderingAttachmentInfo depth = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = slot[H_DSV][0].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = { .depthStencil = { 0.5f, 0 } } };
        const VkRenderingInfo ri = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = { { 0, 0 }, { T_SIDE, T_SIDE } }, .layerCount = 1,
            .colorAttachmentCount = 1, .pColorAttachments = &color, .pDepthAttachment = &depth };
        const dx_pso* g = (const dx_pso*)pso[P_BOUNDS];
        const float blend[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        vk->fn.vkCmdBeginRendering(cmd, &ri);
        vk->fn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g->vk.pipeline);
        CHECK(!dx_bind(a, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g->layout, gargs));
        vk->fn.vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
        vk->fn.vkCmdSetBlendConstants(cmd, blend);
        /* the stored depth is 0.5: inside the bounds on the left, outside on the right */
        for (int right = 0; right < 2; right++) {
            const D3D12_VIEWPORT view = { 0.0f, 0.0f, (float)T_SIDE, (float)T_SIDE, 0.0f, 1.0f };
            const D3D12_RECT half = { right ? (LONG)T_SIDE / 2 : 0, 0,
                                      right ? (LONG)T_SIDE : (LONG)T_SIDE / 2, (LONG)T_SIDE };
            rsx_vk_cmd_viewport(vk, cmd, &view, &half);
            if (g->vk.depth_bounds)
                vk->fn.vkCmdSetDepthBounds(cmd, right ? 0.75f : 0.25f, right ? 1.0f : 0.75f);
            vk->fn.vkCmdDraw(cmd, 3, 1, 0, 0);
        }
        vk->fn.vkCmdEndRendering(cmd);
        t_barrier(cmd);

        const VkBuffer back = ((dx_res*)res[R_RB])->buf.handle;
        const VkBufferCopy words = { 0, 0, 24 };
        vk->fn.vkCmdCopyBuffer(cmd, ((dx_res*)res[R_UAV])->buf.handle, back, 1, &words);
        VkBufferImageCopy pixel = {
            .bufferOffset = 64,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { 1, 1, 1 } };
        vk->fn.vkCmdCopyImageToBuffer(cmd, ((dx_res*)res[R_IMG])->img.handle, VK_IMAGE_LAYOUT_GENERAL,
                                      back, 1, &pixel);
        for (int right = 0; right < 2; right++) {
            pixel.bufferOffset = 128u + 4u * (unsigned)right;
            pixel.imageOffset.x = right ? 12 : 2;
            pixel.imageOffset.y = 8;
            vk->fn.vkCmdCopyImageToBuffer(cmd, ((dx_res*)res[R_RT])->img.handle, VK_IMAGE_LAYOUT_GENERAL,
                                          back, 1, &pixel);
        }
        t_barrier(cmd);
        CHECK(vk->fn.vkEndCommandBuffer(cmd) == VK_SUCCESS);
        CHECK(!dx_submit(1, &cmd));
        CHECK(vk->fn.vkDeviceWaitIdle(vk->device) == VK_SUCCESS);
    }
    {
        static const uint8_t drawn[4] = { 51, 102, 153, 255 }, untouched[4] = { 0, 0, 0, 0 };
        const uint32_t want[6] = { 11, 22, 33, 44, 51, vk->has_null_descriptor ? 0u : 255u };
        uint8_t* m = NULL;
        uint32_t got[6];
        float stored = 0.0f;
        CHECK(SUCCEEDED(res[R_RB]->lpVtbl->Map(res[R_RB], 0, NULL, (void**)&m)) && m);
        memcpy(got, m, sizeof got);
        memcpy(&stored, m + 64, sizeof stored);
        DX_LOG("shader test: compute %u %u %u %u %u %u, image %.1f, pixels %02x%02x%02x%02x %02x%02x%02x%02x\n",
               got[0], got[1], got[2], got[3], got[4], got[5], stored,
               m[128], m[129], m[130], m[131], m[132], m[133], m[134], m[135]);
        CHECK(!memcmp(got, want, sizeof want));
        CHECK(stored == 7.0f);
        CHECK(!memcmp(m + 128, drawn, 4));
        CHECK(!memcmp(m + 132, vk->has_depth_bounds ? untouched : drawn, 4));
        res[R_RB]->lpVtbl->Unmap(res[R_RB], 0, NULL);
    }

done:
    vk->fn.vkDeviceWaitIdle(vk->device);
    for (int i = 0; i < P_COUNT; i++)
        if (pso[i])
            pso[i]->lpVtbl->Release(pso[i]);
    for (int i = 0; i < 3; i++)
        if (rs[i])
            rs[i]->lpVtbl->Release(rs[i]);
    for (int i = 0; i < R_COUNT; i++)
        if (res[i])
            res[i]->lpVtbl->Release(res[i]);
    for (int i = 0; i < H_COUNT; i++)
        if (heaps[i])
            heaps[i]->lpVtbl->Release(heaps[i]);
    if (alloc)
        alloc->lpVtbl->Release(alloc);
    if (cs)
        cs->lpVtbl->Release(cs);
    if (vs)
        vs->lpVtbl->Release(vs);
    if (ps)
        ps->lpVtbl->Release(ps);
    if (why)
        why->lpVtbl->Release(why);
    DX_LOG("shader test (compile, root signatures, pipelines, descriptor sets, depth bounds %s) %s\n",
           vk->has_depth_bounds ? "tested" : "not on this card", bad ? "FAILED" : "PASSED");
    fflush(stderr);
    return bad ? -1 : 0;
}
