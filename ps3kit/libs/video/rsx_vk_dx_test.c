/*
 * ps3recomp - start-up test of the DirectX 12 stand-ins (rsx_vk_dx_core.c and
 * rsx_vk_dx_res.c). Run when validation is on. It calls them the way the
 * renderer does, then destroys everything.
 */
#include "rsx_vk_dx_int.h"

#define T_SIDE  64u
#define T_BYTES (T_SIDE * T_SIDE * 4u)

#define CHECK(x) do { if (!(x)) { DX_LOG("stand-in test: failed at line %d: %s\n", __LINE__, #x); \
    bad = 1; goto done; } } while (0)

static ID3D12Resource* t_make(ID3D12Device* dev, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_DIMENSION dim,
                              DXGI_FORMAT format, UINT64 width, UINT height, UINT16 depth, UINT16 mips,
                              D3D12_RESOURCE_FLAGS flags)
{
    const D3D12_HEAP_PROPERTIES hp = { .Type = heap };
    const D3D12_RESOURCE_DESC rd = {
        .Dimension = dim, .Width = width, .Height = height, .DepthOrArraySize = depth,
        .MipLevels = mips, .Format = format, .SampleDesc = { 1, 0 }, .Flags = flags,
        .Layout = dim == D3D12_RESOURCE_DIMENSION_BUFFER ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                                                         : D3D12_TEXTURE_LAYOUT_UNKNOWN,
    };
    ID3D12Resource* r = NULL;
    if (FAILED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void**)&r)))
        return NULL;
    return r;
}

static void t_barrier(VkCommandBuffer cmd)
{
    VkMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT,
    };
    VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b };
    dx.vk->fn.vkCmdPipelineBarrier2(cmd, &dep);
}

int rsx_vk_dx_test(void)
{
    int bad = 0;
    ID3D12Device* dev = rsx_vk_dx_device();
    if (!dev)
        return -1;
    rsx_vk_device* vk = dx.vk;
    const LONG errors = vk->validation_errors;
    ID3D12CommandQueue* queue = NULL;
    ID3D12Fence* fence = NULL;
    ID3D12CommandAllocator* alloc = NULL;
    ID3D12DescriptorHeap* heaps[4] = {0};
    ID3D12Resource* res[9] = {0};
    IDXGISwapChain3* swap = NULL;
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
    dx_desc* slot[4] = {0};
    static const UINT heap_sizes[4] = { 32, 4, 4, 4 };
    static const D3D12_DESCRIPTOR_HEAP_TYPE heap_types[4] = {
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
        D3D12_DESCRIPTOR_HEAP_TYPE_DSV, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER };

    const D3D12_COMMAND_QUEUE_DESC qd = {0};
    CHECK(event);
    CHECK(SUCCEEDED(dev->lpVtbl->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void**)&queue)));
    CHECK(SUCCEEDED(dev->lpVtbl->CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&fence)));
    CHECK(SUCCEEDED(dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                        &IID_ID3D12CommandAllocator, (void**)&alloc)));
    for (int i = 0; i < 4; i++) {
        const D3D12_DESCRIPTOR_HEAP_DESC hd = { .Type = heap_types[i], .NumDescriptors = heap_sizes[i] };
        D3D12_CPU_DESCRIPTOR_HANDLE h;
        CHECK(SUCCEEDED(dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&heaps[i])));
        heaps[i]->lpVtbl->GetCPUDescriptorHandleForHeapStart(heaps[i], &h);
        slot[i] = (dx_desc*)h.ptr;
        CHECK(slot[i]);
    }

    /* 0 upload, 1 readback, 2 texture, 3 colour target, 4 depth, 5 storage,
     * 6 cube, 7 volume, 8 block compressed */
    res[0] = t_make(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_DIMENSION_BUFFER, DXGI_FORMAT_UNKNOWN,
                    T_BYTES, 1, 1, 1, D3D12_RESOURCE_FLAG_NONE);
    res[1] = t_make(dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_DIMENSION_BUFFER, DXGI_FORMAT_UNKNOWN,
                    T_BYTES * 3u, 1, 1, 1, D3D12_RESOURCE_FLAG_NONE);
    res[2] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM,
                    T_SIDE, T_SIDE, 1, 1, D3D12_RESOURCE_FLAG_NONE);
    res[3] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM,
                    T_SIDE, T_SIDE, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    res[4] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_R32G8X24_TYPELESS,
                    T_SIDE, T_SIDE, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    res[5] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_R32_FLOAT,
                    T_SIDE, T_SIDE, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    res[6] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM,
                    16, 16, 6, 1, D3D12_RESOURCE_FLAG_NONE);
    res[7] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DIMENSION_TEXTURE3D, DXGI_FORMAT_R8G8B8A8_UNORM,
                    8, 8, 8, 1, D3D12_RESOURCE_FLAG_NONE);
    res[8] = t_make(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_BC3_UNORM,
                    T_SIDE, T_SIDE, 1, 0, D3D12_RESOURCE_FLAG_NONE);
    for (int i = 0; i < 9; i++)
        CHECK(res[i]);
    CHECK(res[0]->lpVtbl->GetGPUVirtualAddress(res[0]) != 0);
    {
        VkDeviceSize off = 0;
        CHECK(dx_res_from_va(res[0]->lpVtbl->GetGPUVirtualAddress(res[0]) + 256, &off) == (dx_res*)res[0]);
        CHECK(off == 256);
    }

    /* views */
    {
        dx_desc* s = slot[0];
        D3D12_CPU_DESCRIPTOR_HANDLE h;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd;
        memset(&sd, 0, sizeof sd);
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        h.ptr = (SIZE_T)&s[0];
        dev->lpVtbl->CreateShaderResourceView(dev, res[2], &sd, h);
        CHECK(s[0].view && dx_desc_live(&s[0]));
        sd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        h.ptr = (SIZE_T)&s[1];
        dev->lpVtbl->CreateShaderResourceView(dev, res[4], &sd, h);
        CHECK(s[1].view);
        sd.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
        h.ptr = (SIZE_T)&s[2];
        dev->lpVtbl->CreateShaderResourceView(dev, res[4], &sd, h);
        CHECK(s[2].view && s[2].view != s[1].view);
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        sd.TextureCube.MipLevels = 1;
        h.ptr = (SIZE_T)&s[3];
        dev->lpVtbl->CreateShaderResourceView(dev, res[6], &sd, h);
        CHECK(s[3].view && s[3].dim == RSX_VK_DIM_CUBE);
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        sd.Texture3D.MipLevels = 1;
        h.ptr = (SIZE_T)&s[4];
        dev->lpVtbl->CreateShaderResourceView(dev, res[7], &sd, h);
        CHECK(s[4].view && s[4].dim == RSX_VK_DIM_3D);
        h.ptr = (SIZE_T)&s[5];
        dev->lpVtbl->CreateShaderResourceView(dev, res[8], NULL, h);
        CHECK(s[5].view);
        h.ptr = (SIZE_T)&s[6];
        dev->lpVtbl->CreateUnorderedAccessView(dev, res[5], NULL, NULL, h);
        CHECK(s[6].view);
        h.ptr = (SIZE_T)&slot[1][0];
        dev->lpVtbl->CreateRenderTargetView(dev, res[3], NULL, h);
        CHECK(slot[1][0].view && slot[1][0].width == T_SIDE);
        h.ptr = (SIZE_T)&slot[2][0];
        dev->lpVtbl->CreateDepthStencilView(dev, res[4], NULL, h);
        CHECK(slot[2][0].view);
        D3D12_SAMPLER_DESC smp;
        memset(&smp, 0, sizeof smp);
        smp.Filter = D3D12_FILTER_ANISOTROPIC;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        smp.MaxAnisotropy = 8;
        smp.MaxLOD = D3D12_FLOAT32_MAX;
        smp.BorderColor[0] = 0.25f;
        h.ptr = (SIZE_T)&slot[3][0];
        dev->lpVtbl->CreateSampler(dev, &smp, h);
        CHECK(slot[3][0].sampler);
        D3D12_CPU_DESCRIPTOR_HANDLE from, to;
        from.ptr = (SIZE_T)&s[0];
        to.ptr = (SIZE_T)&s[8];
        dev->lpVtbl->CopyDescriptorsSimple(dev, 3, to, from, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        CHECK(s[10].view == s[2].view);
    }

    /* a texture there and back; new targets must read as zero */
    {
        uint8_t* up = NULL;
        uint8_t* down = NULL;
        CHECK(SUCCEEDED(res[0]->lpVtbl->Map(res[0], 0, NULL, (void**)&up)) && up);
        for (uint32_t i = 0; i < T_BYTES; i++)
            up[i] = (uint8_t)(i * 7u + (i >> 8));
        res[0]->lpVtbl->Unmap(res[0], 0, NULL);
        dx_alloc* a = (dx_alloc*)alloc;
        VkCommandBuffer cmd = dx_alloc_cmd(a);
        CHECK(cmd);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { T_SIDE, T_SIDE, 1 },
        };
        vk->fn.vkCmdCopyBufferToImage(cmd, ((dx_res*)res[0])->buf.handle, ((dx_res*)res[2])->img.handle,
                                      VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        t_barrier(cmd);
        const VkBuffer back = ((dx_res*)res[1])->buf.handle;
        vk->fn.vkCmdCopyImageToBuffer(cmd, ((dx_res*)res[2])->img.handle, VK_IMAGE_LAYOUT_GENERAL, back, 1, &region);
        region.bufferOffset = T_BYTES;
        vk->fn.vkCmdCopyImageToBuffer(cmd, ((dx_res*)res[3])->img.handle, VK_IMAGE_LAYOUT_GENERAL, back, 1, &region);
        region.bufferOffset = T_BYTES * 2u;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        vk->fn.vkCmdCopyImageToBuffer(cmd, ((dx_res*)res[4])->img.handle, VK_IMAGE_LAYOUT_GENERAL, back, 1, &region);
        t_barrier(cmd);
        CHECK(vk->fn.vkEndCommandBuffer(cmd) == VK_SUCCESS);
        CHECK(!dx_submit(1, &cmd));
        CHECK(SUCCEEDED(queue->lpVtbl->Signal(queue, fence, 5)));
        CHECK(SUCCEEDED(fence->lpVtbl->SetEventOnCompletion(fence, 5, event)));
        CHECK(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
        CHECK(fence->lpVtbl->GetCompletedValue(fence) == 5);
        CHECK(SUCCEEDED(res[1]->lpVtbl->Map(res[1], 0, NULL, (void**)&down)) && down);
        uint32_t wrong = 0, not_zero = 0;
        for (uint32_t i = 0; i < T_BYTES; i++)
            wrong += down[i] != (uint8_t)(i * 7u + (i >> 8));
        for (uint32_t i = T_BYTES; i < T_BYTES * 3u; i++)
            not_zero += down[i] != 0;
        res[1]->lpVtbl->Unmap(res[1], 0, NULL);
        DX_LOG("stand-in test: texture round trip %u wrong bytes, new targets %u non-zero bytes\n",
               wrong, not_zero);
        CHECK(!wrong && !not_zero);

        VkDescriptorSet set = VK_NULL_HANDLE;
        VkBuffer cb = VK_NULL_HANDLE;
        VkDeviceSize cb_at = 0;
        const uint32_t four[4] = { 1, 2, 3, 4 };
        CHECK(!dx_alloc_set(a, dx.bind->dsl_cs_buf, &set) && set);
        CHECK(!dx_alloc_constants(a, four, sizeof four, &cb, &cb_at) && cb);
        CHECK(SUCCEEDED(alloc->lpVtbl->Reset(alloc)));
    }

    /* one present of a back buffer */
    {
        ID3D12Resource* back = NULL;
        swap = rsx_vk_dx_swapchain(0, 0);
        CHECK(swap);
        CHECK(SUCCEEDED(swap->lpVtbl->GetBuffer(swap, 0, &IID_ID3D12Resource, (void**)&back)) && back);
        back->lpVtbl->Release(back);
        CHECK(swap->lpVtbl->GetCurrentBackBufferIndex(swap) == 0);
        CHECK(SUCCEEDED(swap->lpVtbl->Present(swap, dx.swap->vsync ? 1u : 0u, 0)));
        CHECK(swap->lpVtbl->GetCurrentBackBufferIndex(swap) == 1);
        CHECK(!dx.swap->extent.width || dx.presented == 1);   /* no width: minimized */
        {
            DXGI_FRAME_STATISTICS st;
            memset(&st, 0xA5, sizeof st);
            CHECK(swap->lpVtbl->GetFrameStatistics(swap, NULL) == E_POINTER);
            CHECK(swap->lpVtbl->GetFrameStatistics(swap, &st) == DXGI_ERROR_UNSUPPORTED);
            CHECK(st.PresentCount == 0 && st.PresentRefreshCount == 0 && st.SyncQPCTime.QuadPart == 0);
        }
    }

    CHECK(!dx_shader_test(dev));
    CHECK(!dx_list_test(dev));

done:
    for (int i = 0; i < 9; i++)
        if (res[i])
            res[i]->lpVtbl->Release(res[i]);
    /* One more submit, so that the released resources are destroyed. */
    if (queue && fence && event && !dx_submit(0, NULL) &&
        SUCCEEDED(queue->lpVtbl->Signal(queue, fence, 6)) &&
        SUCCEEDED(fence->lpVtbl->SetEventOnCompletion(fence, 6, event))) {
        if (WaitForSingleObject(event, 10000) != WAIT_OBJECT_0)
            bad = 1;
        dx_submit(0, NULL);
    }
    for (int i = 0; i < 4; i++)
        if (heaps[i])
            heaps[i]->lpVtbl->Release(heaps[i]);
    if (alloc)
        alloc->lpVtbl->Release(alloc);
    if (fence)
        fence->lpVtbl->Release(fence);
    dx_shutdown();
    if (event)
        CloseHandle(event);
    if (vk->validation_errors != errors)
        bad = 1;
    DX_LOG("stand-in test (device, resources, views, fences, present) %s, %ld validation errors\n",
           bad ? "FAILED" : "PASSED", vk->validation_errors - errors);
    fflush(stderr);
    return bad ? -1 : 0;
}
