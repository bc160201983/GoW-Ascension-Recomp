/*
 * ps3recomp - Windows live renderer on Vulkan: frame and command recording.
 * See rsx_vk_cmd.h.
 */
#include "rsx_vk_cmd.h"

#include <stdio.h>
#include <string.h>

#define VK_LOG(...) fprintf(stderr, "[vulkan] " __VA_ARGS__)

/* The tests look for the VK_ERROR_ text. */
static int cmd_fail(const char* what, VkResult r)
{
    const char* name = "VK_ERROR_(other)";
    switch (r) {
    case VK_ERROR_DEVICE_LOST:          name = "VK_ERROR_DEVICE_LOST"; break;
    case VK_ERROR_OUT_OF_HOST_MEMORY:   name = "VK_ERROR_OUT_OF_HOST_MEMORY"; break;
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: name = "VK_ERROR_OUT_OF_DEVICE_MEMORY"; break;
    default: break;
    }
    VK_LOG("cmd: %s failed: %s (VkResult %d)\n", what, name, (int)r);
    fflush(stderr);
    return -1;
}

static VkCommandBuffer cmd_buf(const rsx_vk_cmd* c)
{
    return c->frames[c->frame].cmd;
}

/* ---------------------------------------------------------------------------
 * Lifecycle and surfaces
 * -------------------------------------------------------------------------*/
int rsx_vk_cmd_init(rsx_vk_cmd* c, rsx_vk_bind* bind, VkDeviceSize upload_bytes)
{
    memset(c, 0, sizeof *c);
    if (!bind || !bind->vk || !bind->vk->device || !upload_bytes)
        return -1;
    rsx_vk_device* vk = bind->vk;
    c->vk = vk;
    c->mem = bind->mem;
    c->bind = bind;

    const VkSemaphoreTypeCreateInfo type = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE };
    const VkSemaphoreCreateInfo si = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type };
    VkResult r = vk->fn.vkCreateSemaphore(vk->device, &si, NULL, &c->timeline);
    for (uint32_t i = 0; r == VK_SUCCESS && i < RSX_VK_FRAMES; i++) {
        rsx_vk_cmd_frame* f = &c->frames[i];
        const VkCommandPoolCreateInfo pi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = vk->queue_family };
        r = vk->fn.vkCreateCommandPool(vk->device, &pi, NULL, &f->pool);
        if (r != VK_SUCCESS)
            break;
        const VkCommandBufferAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = f->pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1 };
        r = vk->fn.vkAllocateCommandBuffers(vk->device, &ai, &f->cmd);
    }
    if (r != VK_SUCCESS) {
        cmd_fail("making the frame objects", r);
        rsx_vk_cmd_shutdown(c);
        return -1;
    }
    for (uint32_t i = 0; i < RSX_VK_FRAMES; i++)
        if (rsx_vk_buffer_make(c->mem, upload_bytes,
                               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                               VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                               VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               RSX_VK_MEM_UPLOAD, &c->frames[i].upload)) {
            rsx_vk_cmd_shutdown(c);
            return -1;
        }
    return 0;
}

void rsx_vk_cmd_shutdown(rsx_vk_cmd* c)
{
    if (!c || !c->vk)
        return;
    rsx_vk_device* vk = c->vk;
    if (vk->device) {
        vk->fn.vkDeviceWaitIdle(vk->device);
        for (uint32_t i = 0; i < RSX_VK_FRAMES; i++) {
            if (c->frames[i].pool)
                vk->fn.vkDestroyCommandPool(vk->device, c->frames[i].pool, NULL);
            rsx_vk_buffer_free(c->mem, &c->frames[i].upload);
        }
        if (c->timeline)
            vk->fn.vkDestroySemaphore(vk->device, c->timeline, NULL);
    }
    memset(c, 0, sizeof *c);
}

int rsx_vk_surface_make(rsx_vk_cmd* c, DXGI_FORMAT format, uint32_t width, uint32_t height,
                        rsx_vk_surface* out)
{
    rsx_vk_format f;
    memset(out, 0, sizeof *out);
    if (rsx_vk_format_find(format, c->mem->depth24, &f)) {
        VK_LOG("cmd: unknown surface format %d\n", (int)format);
        return -1;
    }
    const int ds = !(f.aspects & VK_IMAGE_ASPECT_COLOR_BIT);
    const rsx_vk_image_desc d = { format, VK_IMAGE_TYPE_2D, width, height, 1, 1, 1,
        (VkImageUsageFlags)(ds ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                               : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0 };
    const rsx_vk_view_desc target = { .type = VK_IMAGE_VIEW_TYPE_2D,
                                      .use = ds ? RSX_VK_VIEW_DSV : RSX_VK_VIEW_RTV };
    const rsx_vk_view_desc sampled = { .type = VK_IMAGE_VIEW_TYPE_2D, .use = RSX_VK_VIEW_SAMPLED };
    if (rsx_vk_image_make(c->mem, &d, &out->image) ||
        rsx_vk_view_make(c->mem, &out->image, &target, &out->target) ||
        rsx_vk_view_make(c->mem, &out->image, &sampled, &out->sampled)) {
        rsx_vk_surface_free(c, out);
        return -1;
    }
    out->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return 0;
}

void rsx_vk_surface_free(rsx_vk_cmd* c, rsx_vk_surface* s)
{
    if (!c || !c->vk || !s)
        return;
    for (uint32_t i = 0; i < RSX_VK_MAX_COLOR; i++)
        if (c->color[i] == s)
            c->color[i] = NULL;
    if (c->depth == s)
        c->depth = NULL;
    rsx_vk_view_free(c->vk, &s->target);
    rsx_vk_view_free(c->vk, &s->sampled);
    rsx_vk_image_free(c->mem, &s->image);
    memset(s, 0, sizeof *s);
}

/* ---------------------------------------------------------------------------
 * Frames
 * -------------------------------------------------------------------------*/
static int cmd_wait_value(rsx_vk_cmd* c, uint64_t value)
{
    const VkSemaphoreWaitInfo wi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1, .pSemaphores = &c->timeline, .pValues = &value };
    const VkResult r = c->vk->fn.vkWaitSemaphores(c->vk->device, &wi, UINT64_MAX);
    return r == VK_SUCCESS ? 0 : cmd_fail("vkWaitSemaphores", r);
}

static void cmd_end_rendering(rsx_vk_cmd* c)
{
    if (c->rendering) {
        rsx_vk_cmd_end_rendering(c->vk, cmd_buf(c));
        c->rendering = 0;
    }
}

int rsx_vk_cmd_begin(rsx_vk_cmd* c)
{
    rsx_vk_device* vk = c->vk;
    rsx_vk_cmd_frame* f = &c->frames[c->frame];
    if (c->recording) {
        VK_LOG("cmd: the frame is already being recorded\n");
        return -1;
    }
    if (f->value && cmd_wait_value(c, f->value))
        return -1;
    const VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VkResult r = vk->fn.vkResetCommandPool(vk->device, f->pool, 0);
    if (r == VK_SUCCESS)
        r = vk->fn.vkBeginCommandBuffer(f->cmd, &bi);
    if (r != VK_SUCCESS)
        return cmd_fail("starting a frame", r);
    if (rsx_vk_bind_begin_frame(c->bind, c->frame))
        return -1;
    f->used = 0;
    c->recording = 1;
    c->rendering = 0;
    memset(c->color, 0, sizeof c->color);
    c->n_color = 0;
    c->depth = NULL;
    memset(&c->pso, 0, sizeof c->pso);
    memset(&c->viewport, 0, sizeof c->viewport);
    memset(&c->scissor, 0, sizeof c->scissor);
    memset(c->blend, 0, sizeof c->blend);
    c->stencil_ref = 0;
    c->depth_lo = 0.0f;
    c->depth_hi = 1.0f;
    c->dirty = 1;
    return 0;
}

int rsx_vk_cmd_submit(rsx_vk_cmd* c)
{
    if (!c->recording)
        return -1;
    rsx_vk_device* vk = c->vk;
    rsx_vk_cmd_frame* f = &c->frames[c->frame];
    cmd_end_rendering(c);
    c->recording = 0;
    if (f->used && rsx_vk_buffer_flush(c->mem, &f->upload, 0, f->used))
        return -1;
    VkResult r = vk->fn.vkEndCommandBuffer(f->cmd);
    if (r != VK_SUCCESS)
        return cmd_fail("vkEndCommandBuffer", r);
    const uint64_t value = c->submitted + 1;
    const VkSemaphoreSubmitInfo signal = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = c->timeline, .value = value,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
    const VkCommandBufferSubmitInfo cb = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = f->cmd };
    const VkSubmitInfo2 submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .commandBufferInfoCount = 1, .pCommandBufferInfos = &cb,
        .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signal };
    r = vk->fn.vkQueueSubmit2(vk->queue, 1, &submit, VK_NULL_HANDLE);
    if (r != VK_SUCCESS)
        return cmd_fail("vkQueueSubmit2", r);
    c->submitted = value;
    f->value = value;
    c->frame = (c->frame + 1u) % RSX_VK_FRAMES;
    return 0;
}

int rsx_vk_cmd_wait(rsx_vk_cmd* c)
{
    return c->submitted ? cmd_wait_value(c, c->submitted) : 0;
}

int rsx_vk_cmd_upload(rsx_vk_cmd* c, const void* data, VkDeviceSize size, VkDeviceSize align,
                      rsx_vk_slice* out)
{
    rsx_vk_cmd_frame* f = &c->frames[c->frame];
    memset(out, 0, sizeof *out);
    if (!c->recording || !data || !size)
        return -1;
    if (!align)
        align = 1;
    const VkDeviceSize at = (f->used + align - 1) / align * align;
    if (at > f->upload.size || size > f->upload.size - at) {
        VK_LOG("cmd: the upload buffer of the frame is full (%llu of %llu bytes used, %llu asked)\n",
               (unsigned long long)f->used, (unsigned long long)f->upload.size,
               (unsigned long long)size);
        return -1;
    }
    memcpy((uint8_t*)f->upload.mapped + at, data, (size_t)size);
    f->used = at + size;
    out->buffer = f->upload.handle;
    out->offset = at;
    out->size = size;
    return 0;
}

/* ---------------------------------------------------------------------------
 * Barriers, targets and clears
 * -------------------------------------------------------------------------*/

/* Also used when the layout stays: dynamic rendering does not order two
 * rendering blocks on the same image by itself. */
static void cmd_barrier(rsx_vk_cmd* c, rsx_vk_surface* s, VkImageLayout to)
{
    rsx_vk_cmd_image_layout(c->vk, cmd_buf(c), &s->image, NULL, s->layout, to);
    s->layout = to;
}

void rsx_vk_cmd_layout(rsx_vk_cmd* c, rsx_vk_surface* s, VkImageLayout to)
{
    if (!c->recording || !s)
        return;
    /* Reading after reading needs no barrier. */
    if (s->layout == to && (to == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
                            to == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL))
        return;
    cmd_end_rendering(c);
    cmd_barrier(c, s, to);
}

static int cmd_start_rendering(rsx_vk_cmd* c, uint32_t n, rsx_vk_surface* const* colors,
                               rsx_vk_surface* depth)
{
    VkImageView views[RSX_VK_MAX_COLOR] = {0};
    uint32_t w = UINT32_MAX, h = UINT32_MAX;
    for (uint32_t i = 0; i < n; i++) {
        rsx_vk_surface* s = colors[i];
        if (!s)
            continue;
        cmd_barrier(c, s, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        views[i] = s->target;
        if (s->image.width < w) w = s->image.width;
        if (s->image.height < h) h = s->image.height;
    }
    if (depth) {
        cmd_barrier(c, depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        if (depth->image.width < w) w = depth->image.width;
        if (depth->image.height < h) h = depth->image.height;
    }
    if (w == UINT32_MAX)
        return -1;
    rsx_vk_cmd_begin_rendering(c->vk, cmd_buf(c), w, h, n, views,
                               depth ? depth->target : VK_NULL_HANDLE,
                               depth && (depth->image.format.aspects & VK_IMAGE_ASPECT_STENCIL_BIT),
                               NULL);
    c->rendering = 1;
    c->width = w;
    c->height = h;
    return 0;
}

void rsx_vk_cmd_targets(rsx_vk_cmd* c, uint32_t n_color, rsx_vk_surface* const* colors,
                        rsx_vk_surface* depth)
{
    if (n_color > RSX_VK_MAX_COLOR)
        n_color = RSX_VK_MAX_COLOR;
    int same = n_color == c->n_color && depth == c->depth;
    for (uint32_t i = 0; same && i < n_color; i++)
        same = colors[i] == c->color[i];
    if (same)
        return;
    cmd_end_rendering(c);
    memset(c->color, 0, sizeof c->color);
    for (uint32_t i = 0; i < n_color; i++)
        c->color[i] = colors[i];
    c->n_color = n_color;
    c->depth = depth;
}

static void cmd_clear(rsx_vk_cmd* c, rsx_vk_surface* s, VkImageAspectFlags aspects,
                      const VkClearValue* value, const D3D12_RECT* rect)
{
    int64_t x0 = 0, y0 = 0, x1 = s->image.width, y1 = s->image.height;
    if (!c->recording)
        return;
    if (rect) {
        if (rect->left > x0) x0 = rect->left;
        if (rect->top > y0) y0 = rect->top;
        if (rect->right < x1) x1 = rect->right;
        if (rect->bottom < y1) y1 = rect->bottom;
    }
    if (x1 <= x0 || y1 <= y0)
        return;

    const int is_depth = !(s->image.format.aspects & VK_IMAGE_ASPECT_COLOR_BIT);
    uint32_t index = 0;
    int bound = is_depth && c->depth == s;
    for (uint32_t i = 0; !is_depth && i < c->n_color; i++)
        if (c->color[i] == s) {
            bound = 1;
            index = i;
            break;
        }
    /* Inside the current targets when their render area covers the rectangle,
     * otherwise in a rendering block of its own. */
    if (bound) {
        if (!c->rendering && cmd_start_rendering(c, c->n_color, c->color, c->depth))
            return;
        if (c->width < x1 || c->height < y1)
            bound = 0;
    }
    if (!bound) {
        cmd_end_rendering(c);
        index = 0;
        if (cmd_start_rendering(c, is_depth ? 0u : 1u, &s, is_depth ? s : NULL))
            return;
    }
    const VkClearAttachment a = { aspects, index, *value };
    const VkClearRect r = { { { (int32_t)x0, (int32_t)y0 },
                              { (uint32_t)(x1 - x0), (uint32_t)(y1 - y0) } }, 0, 1 };
    c->vk->fn.vkCmdClearAttachments(cmd_buf(c), 1, &a, 1, &r);
    if (!bound)
        cmd_end_rendering(c);
}

void rsx_vk_cmd_clear_color(rsx_vk_cmd* c, rsx_vk_surface* s, const float rgba[4],
                            const D3D12_RECT* rect)
{
    VkClearValue v;
    if (!s || !(s->image.format.aspects & VK_IMAGE_ASPECT_COLOR_BIT))
        return;
    memcpy(v.color.float32, rgba, sizeof v.color.float32);
    cmd_clear(c, s, VK_IMAGE_ASPECT_COLOR_BIT, &v, rect);
}

void rsx_vk_cmd_clear_depth(rsx_vk_cmd* c, rsx_vk_surface* s, VkImageAspectFlags aspects,
                            float depth, uint8_t stencil, const D3D12_RECT* rect)
{
    VkClearValue v;
    if (!s)
        return;
    aspects &= s->image.format.aspects &
               (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (!aspects)
        return;
    v.depthStencil.depth = depth;
    v.depthStencil.stencil = stencil;
    cmd_clear(c, s, aspects, &v, rect);
}

/* ---------------------------------------------------------------------------
 * State and draws
 * -------------------------------------------------------------------------*/
void rsx_vk_cmd_pipeline(rsx_vk_cmd* c, const rsx_vk_pso* pso)
{
    if (!c->recording)
        return;
    if (!pso || !pso->pipeline) {   /* a draw must not use the one before */
        memset(&c->pso, 0, sizeof c->pso);
        return;
    }
    if (c->pso.pipeline != pso->pipeline) {
        c->vk->fn.vkCmdBindPipeline(cmd_buf(c), VK_PIPELINE_BIND_POINT_GRAPHICS, pso->pipeline);
        c->dirty = 1;
    }
    c->pso = *pso;
}

int rsx_vk_cmd_bindings(rsx_vk_cmd* c, const rsx_vk_gfx_bind* state)
{
    static int told;
    if (!c->recording || !c->pso.pipeline || !state)
        return -1;
    if (c->pso.layout != (c->pso.per_unit ? c->bind->layout_gfx_unit : c->bind->layout_gfx_array)) {
        if (!told++)
            VK_LOG("not done: descriptors for the full-screen passes in the recorder\n");
        return -1;
    }
    rsx_vk_gfx_bind b = *state;
    b.per_unit = c->pso.per_unit;
    return rsx_vk_bind_graphics(c->bind, c->frame, cmd_buf(c), &b);
}

void rsx_vk_cmd_vertex_buffer(rsx_vk_cmd* c, uint32_t slot, const rsx_vk_slice* s, uint32_t stride)
{
    if (!c->recording || !s || !s->buffer || slot >= RSX_VK_MAX_VERTEX)
        return;
    const VkDeviceSize step = stride;
    c->vk->fn.vkCmdBindVertexBuffers2(cmd_buf(c), slot, 1, &s->buffer, &s->offset, &s->size, &step);
}

void rsx_vk_cmd_index_buffer(rsx_vk_cmd* c, const rsx_vk_slice* s, VkIndexType type)
{
    if (!c->recording || !s || !s->buffer)
        return;
    c->vk->fn.vkCmdBindIndexBuffer(cmd_buf(c), s->buffer, s->offset, type);
}

void rsx_vk_cmd_set_viewport(rsx_vk_cmd* c, const D3D12_VIEWPORT* v)
{
    c->viewport = *v;
    c->dirty = 1;
}

void rsx_vk_cmd_set_scissor(rsx_vk_cmd* c, const D3D12_RECT* r)
{
    c->scissor = *r;
    c->dirty = 1;
}

void rsx_vk_cmd_set_stencil_ref(rsx_vk_cmd* c, uint32_t ref)
{
    c->stencil_ref = ref;
    c->dirty = 1;
}

void rsx_vk_cmd_set_blend_factor(rsx_vk_cmd* c, const float rgba[4])
{
    memcpy(c->blend, rgba, sizeof c->blend);
    c->dirty = 1;
}

void rsx_vk_cmd_set_depth_bounds(rsx_vk_cmd* c, float lo, float hi)
{
    c->depth_lo = lo < 0.0f ? 0.0f : lo > 1.0f ? 1.0f : lo;
    c->depth_hi = hi < 0.0f ? 0.0f : hi > 1.0f ? 1.0f : hi;
    c->dirty = 1;
}

/* 1: draw, 0: there is nothing to draw, -1: the draw cannot be done. */
static int cmd_prepare_draw(rsx_vk_cmd* c)
{
    if (!c->recording || !c->pso.pipeline) {
        VK_LOG("cmd: a draw without a pipeline was left out\n");
        return -1;
    }
    if (!(c->viewport.Width > 0.0f) || c->viewport.Height == 0.0f)
        return 0;   /* DirectX 12 draws nothing */
    if (!c->rendering && cmd_start_rendering(c, c->n_color, c->color, c->depth)) {
        VK_LOG("cmd: a draw without a render target was left out\n");
        return -1;
    }
    if (c->dirty) {
        rsx_vk_cmd_viewport(c->vk, cmd_buf(c), &c->viewport, &c->scissor);
        c->vk->fn.vkCmdSetStencilReference(cmd_buf(c), VK_STENCIL_FACE_FRONT_AND_BACK, c->stencil_ref);
        c->vk->fn.vkCmdSetBlendConstants(cmd_buf(c), c->blend);
        /* Only for a pipeline that has it as dynamic state. */
        if (c->pso.depth_bounds)
            c->vk->fn.vkCmdSetDepthBounds(cmd_buf(c), c->depth_lo, c->depth_hi);
        c->dirty = 0;
    }
    return 1;
}

int rsx_vk_cmd_draw(rsx_vk_cmd* c, uint32_t vertices, uint32_t first_vertex)
{
    const int r = cmd_prepare_draw(c);
    if (r > 0)
        c->vk->fn.vkCmdDraw(cmd_buf(c), vertices, 1, first_vertex, 0);
    return r < 0 ? -1 : 0;
}

int rsx_vk_cmd_draw_indexed(rsx_vk_cmd* c, uint32_t indices, uint32_t first_index,
                            int32_t base_vertex)
{
    const int r = cmd_prepare_draw(c);
    if (r > 0)
        c->vk->fn.vkCmdDrawIndexed(cmd_buf(c), indices, 1, first_index, base_vertex, 0);
    return r < 0 ? -1 : 0;
}

int rsx_vk_cmd_readback(rsx_vk_cmd* c, rsx_vk_surface* s, VkImageAspectFlags aspect,
                        const rsx_vk_buffer* to, VkDeviceSize offset, VkDeviceSize row_pitch)
{
    VkBufferImageCopy region;
    if (!c->recording || !s || !to ||
        rsx_vk_image_region(&s->image, aspect, 0, 0, to, offset, row_pitch, &region))
        return -1;
    cmd_end_rendering(c);
    rsx_vk_cmd_layout(c, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    rsx_vk_cmd_image_readback(c->vk, cmd_buf(c), &s->image, to, 1, &region);
    rsx_vk_cmd_buffer_barrier(c->vk, cmd_buf(c), to,
        VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    return 0;
}
