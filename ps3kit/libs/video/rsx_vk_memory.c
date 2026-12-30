/*
 * ps3recomp - Windows live renderer on Vulkan. See rsx_vk_memory.h.
 *
 * The file, in order: messages, ranges inside a block, blocks, buffers, images,
 * commands, self-tests.
 */
#include "rsx_vk_memory.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_LOG(...) fprintf(stderr, "[vulkan] " __VA_ARGS__)

#define MEM_BLOCK_SIZE ((VkDeviceSize)64 << 20)

typedef struct mem_range {
    VkDeviceSize offset, size;
} mem_range;

struct rsx_vk_block {
    rsx_vk_block*  next;
    VkDeviceMemory memory;
    uint8_t*       mapped;      /* the whole block, when the processor can see it */
    VkDeviceSize   size;        /* a multiple of the atom size */
    uint32_t       type;
    int            coherent;
    int            images;      /* holds only images (else only buffers), never mapped */
    int            own;         /* made for one buffer or image */
    uint32_t       live;        /* buffers or images in it */
    mem_range*     free;        /* sorted, never touching each other */
    uint32_t       free_count, free_cap;
};

/* A piece of a block. */
typedef struct mem_spot {
    rsx_vk_block* block;
    VkDeviceSize  offset, reserved;
} mem_spot;

/* ---------------------------------------------------------------------------
 * Messages
 * -------------------------------------------------------------------------*/

/* The tests look for the VK_ERROR_ text. */
static int mem_fail(const char* what, VkResult r)
{
    const char* name = "VK_ERROR_(other)";
    switch (r) {
    case VK_ERROR_DEVICE_LOST:          name = "VK_ERROR_DEVICE_LOST"; break;
    case VK_ERROR_OUT_OF_HOST_MEMORY:   name = "VK_ERROR_OUT_OF_HOST_MEMORY"; break;
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: name = "VK_ERROR_OUT_OF_DEVICE_MEMORY"; break;
    case VK_ERROR_TOO_MANY_OBJECTS:     name = "VK_ERROR_TOO_MANY_OBJECTS"; break;
    case VK_ERROR_MEMORY_MAP_FAILED:    name = "VK_ERROR_MEMORY_MAP_FAILED"; break;
    default: break;
    }
    VK_LOG("%s failed: %s (VkResult %d)\n", what, name, (int)r);
    fflush(stderr);
    return -1;
}

/* ---------------------------------------------------------------------------
 * Ranges inside a block
 * -------------------------------------------------------------------------*/

/* a is a power of two. */
static VkDeviceSize mem_align(VkDeviceSize v, VkDeviceSize a)
{
    return (v + a - 1) & ~(a - 1);
}

/* First fit. 1: taken, 0: no room. */
static int mem_take(rsx_vk_block* b, VkDeviceSize size, VkDeviceSize align, VkDeviceSize* offset)
{
    /* Something live sits between any two free ranges, so there are at most
     * live + 1 of them. Room for that is made here: giving back never fails. */
    const uint32_t need = b->live + 2;
    if (need > b->free_cap) {
        const uint32_t cap = need * 2;
        mem_range* bigger = (mem_range*)realloc(b->free, cap * sizeof *bigger);
        if (!bigger)
            return 0;
        b->free = bigger;
        b->free_cap = cap;
    }
    for (uint32_t i = 0; i < b->free_count; i++) {
        const mem_range r = b->free[i];
        const VkDeviceSize at = mem_align(r.offset, align);
        const VkDeviceSize head = at - r.offset;
        if (head > r.size || r.size - head < size)
            continue;
        const mem_range tail = { at + size, r.size - head - size };
        const size_t after = (b->free_count - i - 1) * sizeof *b->free;
        if (head && tail.size) {
            memmove(&b->free[i + 2], &b->free[i + 1], after);
            b->free[i].size = head;
            b->free[i + 1] = tail;
            b->free_count++;
        } else if (head) {
            b->free[i].size = head;
        } else if (tail.size) {
            b->free[i] = tail;
        } else {
            memmove(&b->free[i], &b->free[i + 1], after);
            b->free_count--;
        }
        b->live++;
        *offset = at;
        return 1;
    }
    return 0;
}

static void mem_give(rsx_vk_block* b, VkDeviceSize offset, VkDeviceSize size)
{
    uint32_t i = 0;
    while (i < b->free_count && b->free[i].offset < offset)
        i++;
    const int joins_before = i > 0 && b->free[i - 1].offset + b->free[i - 1].size == offset;
    const int joins_after = i < b->free_count && offset + size == b->free[i].offset;
    if (joins_before && joins_after) {
        b->free[i - 1].size += size + b->free[i].size;
        memmove(&b->free[i], &b->free[i + 1], (b->free_count - i - 1) * sizeof *b->free);
        b->free_count--;
    } else if (joins_before) {
        b->free[i - 1].size += size;
    } else if (joins_after) {
        b->free[i].offset = offset;
        b->free[i].size += size;
    } else {
        memmove(&b->free[i + 1], &b->free[i], (b->free_count - i) * sizeof *b->free);
        b->free[i].offset = offset;
        b->free[i].size = size;
        b->free_count++;
    }
    b->live--;
}

/* ---------------------------------------------------------------------------
 * Blocks
 * -------------------------------------------------------------------------*/

/* The best of the allowed memory types, UINT32_MAX when none can be used. */
static uint32_t mem_pick_type(const rsx_vk_memory* m, uint32_t allowed, rsx_vk_mem_use use,
                              int require_local)
{
    /* These need device features that are not turned on. */
    const VkMemoryPropertyFlags never =
        VK_MEMORY_PROPERTY_PROTECTED_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT |
        VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD |
        VK_MEMORY_PROPERTY_RDMA_CAPABLE_BIT_NV;
    const VkMemoryPropertyFlags need = use == RSX_VK_MEM_DEVICE
        ? (require_local ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : 0u)
        : VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    uint32_t best = UINT32_MAX;
    int best_score = -1;

    for (uint32_t i = 0; i < m->props.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags f = m->props.memoryTypes[i].propertyFlags;
        const int local = (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
        const int visible = (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        const int coherent = (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        const int cached = (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
        int score;
        if (!(allowed & (1u << i)) || (f & never) || (f & need) != need)
            continue;
        if (use == RSX_VK_MEM_DEVICE)
            score = require_local ? !visible : (4 * !visible + 2 * !cached + coherent);
        else if (use == RSX_VK_MEM_UPLOAD) score = 4 * !local + 2 * coherent + !cached;
        else                               score = 4 * cached + 2 * !local + coherent;
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    return best;
}

static void mem_block_free(rsx_vk_memory* m, rsx_vk_block* b)
{
    if (b->memory)
        m->vk->fn.vkFreeMemory(m->vk->device, b->memory, NULL);   /* unmaps it too */
    free(b->free);
    free(b);
}

/* image: the one that needs the block, or none for a buffer. dedicated: the block
 * must hold nothing else. map_it: map host-visible memory (never for DEVICE/images). */
static VkResult mem_block_make(rsx_vk_memory* m, uint32_t type, VkDeviceSize need,
                               VkImage image, int dedicated, int map_it, rsx_vk_block** out)
{
    rsx_vk_device* vk = m->vk;
    const VkMemoryType t = m->props.memoryTypes[type];
    const VkDeviceSize eighth = m->props.memoryHeaps[t.heapIndex].size / 8;
    const VkDeviceSize common = eighth < MEM_BLOCK_SIZE ? eighth : MEM_BLOCK_SIZE;
    rsx_vk_block* b = (rsx_vk_block*)calloc(1, sizeof *b);
    if (!b)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    b->free_cap = 8;
    b->free = (mem_range*)calloc(b->free_cap, sizeof *b->free);
    if (!b->free) {
        free(b);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    b->type = type;
    b->coherent = (t.propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    b->images = image != VK_NULL_HANDLE;
    b->own = dedicated || need > common / 2;
    /* A dedicated allocation must have exactly the size the image asks for. */
    b->size = b->images && b->own ? need : mem_align(b->own ? need : common, m->atom);
    b->free[0].size = b->size;
    b->free_count = 1;

    VkMemoryDedicatedAllocateInfo di = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = image,
    };
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = b->images && b->own ? &di : NULL,
        .allocationSize = b->size,
        .memoryTypeIndex = type,
    };
    VkResult r = vk->fn.vkAllocateMemory(vk->device, &ai, NULL, &b->memory);
    if (r != VK_SUCCESS)
        b->memory = VK_NULL_HANDLE;
    if (r == VK_SUCCESS && map_it && (t.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
        void* p = NULL;
        r = vk->fn.vkMapMemory(vk->device, b->memory, 0, VK_WHOLE_SIZE, 0, &p);
        b->mapped = (uint8_t*)p;
    }
    if (r != VK_SUCCESS) {
        mem_block_free(m, b);
        return r;
    }
    b->next = m->blocks;
    m->blocks = b;
    *out = b;
    return VK_SUCCESS;
}

/* image and dedicated: as for mem_block_make. */
static int mem_alloc(rsx_vk_memory* m, const VkMemoryRequirements* req, rsx_vk_mem_use use,
                     VkImage image, int dedicated, mem_spot* out)
{
    /* Buffers take whole atoms, so that a flush or invalidate never reaches a
     * neighbour. Image memory and DEVICE buffers (including GTT spillover) are not mapped. */
    const int images = image != VK_NULL_HANDLE;
    const int map_it = !images && use != RSX_VK_MEM_DEVICE;
    const VkDeviceSize atom = images ? 1 : m->atom;
    const VkDeviceSize align = req->alignment > atom ? req->alignment : atom;
    const VkDeviceSize size = mem_align(req->size, atom);
    uint32_t allowed = req->memoryTypeBits;
    int require_local = use == RSX_VK_MEM_DEVICE;
    int spilled = 0;
    VkResult r = VK_SUCCESS;
    int found = 0;

    AcquireSRWLockExclusive(&m->lock);
    while (!found) {
        uint32_t type = mem_pick_type(m, allowed, use, require_local);
        if (type == UINT32_MAX && require_local) {
            require_local = 0;
            spilled = 1;
            type = mem_pick_type(m, allowed, use, 0);
        }
        rsx_vk_block* b;
        if (type == UINT32_MAX)
            break;
        for (b = dedicated ? NULL : m->blocks; b; b = b->next)
            if (b->type == type && b->images == images && (b->mapped != NULL) == map_it &&
                mem_take(b, size, align, &out->offset))
                break;
        if (!b) {
            r = mem_block_make(m, type, size, image, dedicated, map_it, &b);
            if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY) {   /* the next best type */
                allowed &= ~(1u << type);
                continue;
            }
            if (r != VK_SUCCESS || !mem_take(b, size, align, &out->offset))
                break;
        }
        out->block = b;
        out->reserved = size;
        found = 1;
    }
    ReleaseSRWLockExclusive(&m->lock);
    if (found) {
        if (spilled) {
            static volatile LONG spill_logged;
            if (!InterlockedExchange(&spill_logged, 1))
                VK_LOG("memory: DEVICE_LOCAL full, spilling to host-visible system memory (GTT)\n");
        }
        return 0;
    }
    if (r != VK_SUCCESS)
        return mem_fail("vkAllocateMemory or vkMapMemory", r);
    VK_LOG("no memory type for %s (use %d, allowed types 0x%X)\n",
           images ? "an image" : "a buffer", (int)use, (unsigned)req->memoryTypeBits);
    return -1;
}

/* One empty block of each type and kind is kept for the next one. */
static void mem_drop_if_empty(rsx_vk_memory* m, rsx_vk_block* b)
{
    if (b->live)
        return;
    if (!b->own) {
        int spare = 0;
        for (rsx_vk_block* o = m->blocks; o; o = o->next)
            spare |= o != b && o->type == b->type && o->images == b->images &&
                     (o->mapped != NULL) == (b->mapped != NULL) && !o->own && !o->live;
        if (!spare)
            return;
    }
    rsx_vk_block** link = &m->blocks;
    while (*link != b)
        link = &(*link)->next;
    *link = b->next;
    mem_block_free(m, b);
}

static void mem_release(rsx_vk_memory* m, rsx_vk_block* b, VkDeviceSize offset, VkDeviceSize size)
{
    AcquireSRWLockExclusive(&m->lock);
    mem_give(b, offset, size);
    mem_drop_if_empty(m, b);
    ReleaseSRWLockExclusive(&m->lock);
}

int rsx_vk_memory_init(rsx_vk_memory* m, rsx_vk_device* vk)
{
    memset(m, 0, sizeof *m);
    if (!vk || !vk->device) {
        VK_LOG("memory: there is no device\n");
        return -1;
    }
    m->vk = vk;
    m->atom = vk->props.limits.nonCoherentAtomSize ? vk->props.limits.nonCoherentAtomSize : 1;
    vk->fn.vkGetPhysicalDeviceMemoryProperties(vk->physical, &m->props);
    m->depth24 = rsx_vk_pick_depth24(vk);
    if (m->depth24 == VK_FORMAT_UNDEFINED) {
        VK_LOG("the graphics card has no usable depth format with stencil\n");
        return -1;
    }
    VK_LOG("24-bit depth with stencil: %s\n", m->depth24 == VK_FORMAT_D24_UNORM_S8_UINT
               ? "D24_UNORM_S8_UINT" : "D32_SFLOAT_S8_UINT (no D24 on this card)");
    for (uint32_t i = 0; i < m->props.memoryHeapCount; i++) {
        const VkMemoryHeap h = m->props.memoryHeaps[i];
        VK_LOG("memory heap %u: %llu MB%s\n", i, (unsigned long long)(h.size >> 20),
               (h.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? " (DEVICE_LOCAL)" : "");
    }
    for (uint32_t i = 0; i < m->props.memoryTypeCount; i++) {
        const VkMemoryType t = m->props.memoryTypes[i];
        const VkMemoryPropertyFlags f = t.propertyFlags;
        VK_LOG("memory type %u: heap %u flags 0x%X (%s%s%s%s)\n", i, t.heapIndex, (unsigned)f,
               (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? "DL " : "",
               (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? "HV " : "",
               (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? "HC " : "",
               (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? "CACHED" : "");
    }
    return 0;
}

void rsx_vk_memory_shutdown(rsx_vk_memory* m)
{
    uint32_t live = 0;
    if (m->vk && m->vk->device) {
        m->vk->fn.vkDeviceWaitIdle(m->vk->device);
        while (m->blocks) {
            rsx_vk_block* b = m->blocks;
            m->blocks = b->next;
            live += b->live;
            mem_block_free(m, b);
        }
        if (live)
            VK_LOG("memory: %u buffers or images were not freed before the shutdown\n", live);
    }
    memset(m, 0, sizeof *m);
}

/* ---------------------------------------------------------------------------
 * Buffers
 * -------------------------------------------------------------------------*/
int rsx_vk_buffer_make(rsx_vk_memory* m, VkDeviceSize size, VkBufferUsageFlags usage,
                       rsx_vk_mem_use use, rsx_vk_buffer* out)
{
    rsx_vk_device* vk = m->vk;
    VkMemoryRequirements req;
    mem_spot spot;
    memset(out, 0, sizeof *out);
    if (size == 0) {
        VK_LOG("a buffer of 0 bytes was asked for\n");
        return -1;
    }
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkResult r = vk->fn.vkCreateBuffer(vk->device, &bi, NULL, &out->handle);
    if (r != VK_SUCCESS) {
        out->handle = VK_NULL_HANDLE;
        return mem_fail("vkCreateBuffer", r);
    }
    out->size = size;
    vk->fn.vkGetBufferMemoryRequirements(vk->device, out->handle, &req);
    if (mem_alloc(m, &req, use, VK_NULL_HANDLE, 0, &spot)) {
        rsx_vk_buffer_free(m, out);
        return -1;
    }
    out->block = spot.block;
    out->coherent = spot.block->coherent;
    out->offset = spot.offset;
    out->reserved = spot.reserved;
    r = vk->fn.vkBindBufferMemory(vk->device, out->handle, out->block->memory, out->offset);
    if (r != VK_SUCCESS) {
        rsx_vk_buffer_free(m, out);
        return mem_fail("vkBindBufferMemory", r);
    }
    if (use != RSX_VK_MEM_DEVICE)
        out->mapped = out->block->mapped + out->offset;
    return 0;
}

void rsx_vk_buffer_free(rsx_vk_memory* m, rsx_vk_buffer* b)
{
    if (b->handle)
        m->vk->fn.vkDestroyBuffer(m->vk->device, b->handle, NULL);
    if (b->block)
        mem_release(m, b->block, b->offset, b->reserved);
    memset(b, 0, sizeof *b);
}

static int mem_mapped_range_ok(const rsx_vk_buffer* b, VkDeviceSize offset, VkDeviceSize size)
{
    if (b->mapped && size <= b->size && offset <= b->size - size)
        return 1;
    VK_LOG("buffer access refused: offset %llu, %llu bytes, buffer of %llu bytes, %s\n",
           (unsigned long long)offset, (unsigned long long)size, (unsigned long long)b->size,
           b->mapped ? "mapped" : "not mapped");
    return 0;
}

static int mem_sync(rsx_vk_memory* m, const rsx_vk_buffer* b, VkDeviceSize offset, VkDeviceSize size,
                    int to_device)
{
    rsx_vk_device* vk = m->vk;
    if (!mem_mapped_range_ok(b, offset, size))
        return -1;
    /* Coherent memory does not need it. With validation on it is done anyway,
     * so that the ranges are checked on cards that only have coherent memory. */
    if (size == 0 || (b->block->coherent && !vk->validation))
        return 0;
    const VkDeviceSize start = (b->offset + offset) & ~(m->atom - 1);
    const VkDeviceSize end = mem_align(b->offset + offset + size, m->atom);
    VkMappedMemoryRange range = {
        .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
        .memory = b->block->memory,
        .offset = start,
        .size = end - start,   /* inside the block: its size is whole atoms */
    };
    const VkResult r = to_device ? vk->fn.vkFlushMappedMemoryRanges(vk->device, 1, &range)
                                 : vk->fn.vkInvalidateMappedMemoryRanges(vk->device, 1, &range);
    if (r != VK_SUCCESS)
        return mem_fail(to_device ? "vkFlushMappedMemoryRanges" : "vkInvalidateMappedMemoryRanges", r);
    return 0;
}

int rsx_vk_buffer_flush(rsx_vk_memory* m, const rsx_vk_buffer* b, VkDeviceSize offset, VkDeviceSize size)
{
    return mem_sync(m, b, offset, size, 1);
}

int rsx_vk_buffer_invalidate(rsx_vk_memory* m, const rsx_vk_buffer* b, VkDeviceSize offset, VkDeviceSize size)
{
    return mem_sync(m, b, offset, size, 0);
}

int rsx_vk_buffer_write(rsx_vk_memory* m, const rsx_vk_buffer* b, VkDeviceSize offset,
                        const void* data, VkDeviceSize size)
{
    if (!mem_mapped_range_ok(b, offset, size))
        return -1;
    memcpy((uint8_t*)b->mapped + offset, data, (size_t)size);
    return mem_sync(m, b, offset, size, 1);
}

int rsx_vk_buffer_read(rsx_vk_memory* m, const rsx_vk_buffer* b, VkDeviceSize offset,
                       void* data, VkDeviceSize size)
{
    if (mem_sync(m, b, offset, size, 0))
        return -1;
    memcpy(data, (const uint8_t*)b->mapped + offset, (size_t)size);
    return 0;
}

/* ---------------------------------------------------------------------------
 * Images
 * -------------------------------------------------------------------------*/
static uint32_t mem_mip_size(uint32_t v, uint32_t mip)
{
    v >>= mip;
    return v ? v : 1;
}

/* NULL when the card can make it, otherwise the reason it cannot. */
static const char* mem_why_no_image(const rsx_vk_device* vk, const VkImageCreateInfo* ci)
{
    const VkExtent3D e = ci->extent;
    uint32_t largest = e.width > e.height ? e.width : e.height;
    VkImageFormatProperties can;
    if (largest < e.depth)
        largest = e.depth;
    if (!e.width || !e.height || !e.depth || !ci->mipLevels || !ci->arrayLayers)
        return "a size of 0";
    if (vk->fn.vkGetPhysicalDeviceImageFormatProperties(vk->physical, ci->format, ci->imageType,
            ci->tiling, ci->usage, ci->flags, &can) != VK_SUCCESS)
        return "the graphics card does not support this format and use";
    if (e.width > can.maxExtent.width || e.height > can.maxExtent.height ||
        e.depth > can.maxExtent.depth || ci->arrayLayers > can.maxArrayLayers)
        return "too large for the graphics card";
    if (ci->mipLevels > can.maxMipLevels || (largest >> (ci->mipLevels - 1)) == 0)
        return "too many mip levels";
    return NULL;
}

int rsx_vk_image_make(rsx_vk_memory* m, const rsx_vk_image_desc* d, rsx_vk_image* out)
{
    rsx_vk_device* vk = m->vk;
    mem_spot spot;
    memset(out, 0, sizeof *out);
    if (rsx_vk_format_find(d->format, m->depth24, &out->format)) {
        VK_LOG("image refused: DirectX format %d is not in rsx_vk_format.h\n", (int)d->format);
        return -1;
    }
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = d->flags,
        .imageType = d->type,
        .format = out->format.format,
        .extent = { d->width, d->height, d->depth },
        .mipLevels = d->mips,
        .arrayLayers = d->layers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = d->usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    const char* why = mem_why_no_image(vk, &ci);
    if (why) {
        VK_LOG("image refused: %s (DirectX format %d, VkFormat %d, %ux%ux%u, %u mips, %u layers, usage 0x%X)\n",
               why, (int)d->format, (int)ci.format, d->width, d->height, d->depth, d->mips, d->layers,
               (unsigned)d->usage);
        return -1;
    }
    VkResult r = vk->fn.vkCreateImage(vk->device, &ci, NULL, &out->handle);
    if (r != VK_SUCCESS) {
        out->handle = VK_NULL_HANDLE;
        return mem_fail("vkCreateImage", r);
    }
    out->width = d->width;
    out->height = d->height;
    out->depth = d->depth;
    out->mips = d->mips;
    out->layers = d->layers;

    VkMemoryDedicatedRequirements alone = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS };
    VkMemoryRequirements2 req = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
        .pNext = &alone,
    };
    VkImageMemoryRequirementsInfo2 info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
        .image = out->handle,
    };
    vk->fn.vkGetImageMemoryRequirements2(vk->device, &info, &req);
    if (mem_alloc(m, &req.memoryRequirements, RSX_VK_MEM_DEVICE, out->handle,
                  alone.requiresDedicatedAllocation || alone.prefersDedicatedAllocation, &spot)) {
        rsx_vk_image_free(m, out);
        return -1;
    }
    out->block = spot.block;
    out->offset = spot.offset;
    out->reserved = spot.reserved;
    r = vk->fn.vkBindImageMemory(vk->device, out->handle, out->block->memory, out->offset);
    if (r != VK_SUCCESS) {
        rsx_vk_image_free(m, out);
        return mem_fail("vkBindImageMemory", r);
    }
    return 0;
}

void rsx_vk_image_free(rsx_vk_memory* m, rsx_vk_image* img)
{
    if (img->handle)
        m->vk->fn.vkDestroyImage(m->vk->device, img->handle, NULL);
    if (img->block)
        mem_release(m, img->block, img->offset, img->reserved);
    memset(img, 0, sizeof *img);
}

void rsx_vk_image_rows(const rsx_vk_image* img, VkImageAspectFlags aspect, uint32_t mip,
                       VkDeviceSize* row_bytes, uint32_t* rows)
{
    const rsx_vk_format* f = &img->format;
    const uint32_t blocks = (mem_mip_size(img->width, mip) + f->block_w - 1) / f->block_w;
    *row_bytes = (VkDeviceSize)blocks * rsx_vk_format_copy_bytes(f, aspect);
    *rows = (mem_mip_size(img->height, mip) + f->block_h - 1) / f->block_h;
}

int rsx_vk_image_region(const rsx_vk_image* img, VkImageAspectFlags aspect, uint32_t mip,
                        uint32_t layer, const rsx_vk_buffer* b, VkDeviceSize offset,
                        VkDeviceSize row_pitch, VkBufferImageCopy* out)
{
    const rsx_vk_format* f = &img->format;
    const uint32_t unit = rsx_vk_format_copy_bytes(f, aspect);
    const uint32_t step = (f->aspects & VK_IMAGE_ASPECT_COLOR_BIT) ? unit : 4;
    const char* why = NULL;
    VkDeviceSize row = 0, need = 0;
    uint32_t rows = 0;

    /* One aspect at a time: depth and stencil are separate in a buffer. */
    if (mip >= img->mips || layer >= img->layers || !(aspect & f->aspects) || (aspect & (aspect - 1))) {
        why = "no such part of the image";
    } else {
        rsx_vk_image_rows(img, aspect, mip, &row, &rows);
        need = row_pitch * ((VkDeviceSize)rows * mem_mip_size(img->depth, mip) - 1) + row;
        if (row_pitch < row || row_pitch % unit)
            why = "wrong row pitch";
        else if (offset % step)
            why = "wrong offset";
        else if (offset > b->size || need > b->size - offset)
            why = "the buffer is too small";
    }
    if (why) {
        VK_LOG("image copy refused: %s (VkFormat %d, aspect 0x%X, mip %u, layer %u, offset %llu, pitch %llu, buffer of %llu bytes)\n",
               why, (int)f->format, (unsigned)aspect, mip, layer, (unsigned long long)offset,
               (unsigned long long)row_pitch, (unsigned long long)b->size);
        return -1;
    }
    *out = (VkBufferImageCopy){
        .bufferOffset = offset,
        .bufferRowLength = (uint32_t)(row_pitch / unit) * f->block_w,   /* in pixels */
        .imageSubresource = { aspect, mip, layer, 1 },
        .imageExtent = { mem_mip_size(img->width, mip), mem_mip_size(img->height, mip),
                         mem_mip_size(img->depth, mip) },
    };
    return 0;
}

/* ---------------------------------------------------------------------------
 * Commands
 * -------------------------------------------------------------------------*/

/* What the graphics card can do with an image in this layout. */
static void mem_layout_use(VkImageLayout layout, VkPipelineStageFlags2* stage, VkAccessFlags2* access)
{
    const VkPipelineStageFlags2 shaders = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    const VkPipelineStageFlags2 depth = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    switch (layout) {
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        *access = VK_ACCESS_2_TRANSFER_READ_BIT;
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        *access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        *stage = shaders;
        *access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        break;
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        *access = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        *stage = depth;
        *access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                  VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
        *stage = depth | shaders;
        *access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        break;
    default:   /* GENERAL can be anything. UNDEFINED: memory that was used before */
        *stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        *access = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        break;
    }
}

void rsx_vk_cmd_image_layout(rsx_vk_device* vk, VkCommandBuffer cmd, const rsx_vk_image* img,
                             const VkImageSubresourceRange* range,
                             VkImageLayout from, VkImageLayout to)
{
    const VkAccessFlags2 writes = VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT |
        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    const VkImageSubresourceRange all = { img->format.aspects, 0, img->mips, 0, img->layers };
    VkImageMemoryBarrier2 bar = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .oldLayout = from,
        .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img->handle,
        .subresourceRange = range ? *range : all,
    };
    mem_layout_use(from, &bar.srcStageMask, &bar.srcAccessMask);
    mem_layout_use(to, &bar.dstStageMask, &bar.dstAccessMask);
    bar.srcAccessMask &= writes;   /* after a read, waiting is enough */
    VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &bar,
    };
    vk->fn.vkCmdPipelineBarrier2(cmd, &dep);
}

void rsx_vk_cmd_image_upload(rsx_vk_device* vk, VkCommandBuffer cmd, const rsx_vk_buffer* from,
                             const rsx_vk_image* to, uint32_t count, const VkBufferImageCopy* regions)
{
    vk->fn.vkCmdCopyBufferToImage(cmd, from->handle, to->handle,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, regions);
}

void rsx_vk_cmd_image_readback(rsx_vk_device* vk, VkCommandBuffer cmd, const rsx_vk_image* from,
                               const rsx_vk_buffer* to, uint32_t count, const VkBufferImageCopy* regions)
{
    vk->fn.vkCmdCopyImageToBuffer(cmd, from->handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  to->handle, count, regions);
}

void rsx_vk_cmd_buffer_barrier(rsx_vk_device* vk, VkCommandBuffer cmd, const rsx_vk_buffer* b,
                               VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                               VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access)
{
    VkBufferMemoryBarrier2 bar = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = b->handle,
        .size = VK_WHOLE_SIZE,
    };
    VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .bufferMemoryBarrierCount = 1,
        .pBufferMemoryBarriers = &bar,
    };
    vk->fn.vkCmdPipelineBarrier2(cmd, &dep);
}

static void mem_oneshot_release(rsx_vk_device* vk, rsx_vk_oneshot* o)
{
    if (o->done)
        vk->fn.vkDestroyFence(vk->device, o->done, NULL);
    if (o->pool)
        vk->fn.vkDestroyCommandPool(vk->device, o->pool, NULL);   /* and its command buffer */
    memset(o, 0, sizeof *o);
}

int rsx_vk_oneshot_begin(rsx_vk_device* vk, rsx_vk_oneshot* o)
{
    VkCommandPoolCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = vk->queue_family,
    };
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    memset(o, 0, sizeof *o);
    VkResult r = vk->fn.vkCreateCommandPool(vk->device, &pi, NULL, &o->pool);
    if (r == VK_SUCCESS) {
        VkCommandBufferAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = o->pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        r = vk->fn.vkAllocateCommandBuffers(vk->device, &ai, &o->cmd);
    }
    if (r == VK_SUCCESS)
        r = vk->fn.vkCreateFence(vk->device, &fi, NULL, &o->done);
    if (r == VK_SUCCESS)
        r = vk->fn.vkBeginCommandBuffer(o->cmd, &bi);
    if (r != VK_SUCCESS) {
        mem_oneshot_release(vk, o);
        return mem_fail("starting one-time commands", r);
    }
    return 0;
}

int rsx_vk_oneshot_finish(rsx_vk_device* vk, rsx_vk_oneshot* o)
{
    VkResult r = vk->fn.vkEndCommandBuffer(o->cmd);
    if (r == VK_SUCCESS) {
        VkCommandBufferSubmitInfo cmd = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
            .commandBuffer = o->cmd,
        };
        VkSubmitInfo2 submit = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .commandBufferInfoCount = 1,
            .pCommandBufferInfos = &cmd,
        };
        r = vk->fn.vkQueueSubmit2(vk->queue, 1, &submit, o->done);
        if (r == VK_SUCCESS) {
            r = vk->fn.vkWaitForFences(vk->device, 1, &o->done, VK_TRUE, UINT64_MAX);
            if (r != VK_SUCCESS)
                vk->fn.vkDeviceWaitIdle(vk->device);
        }
    }
    mem_oneshot_release(vk, o);
    return r == VK_SUCCESS ? 0 : mem_fail("running one-time commands", r);
}

/* ---------------------------------------------------------------------------
 * Self-tests
 * -------------------------------------------------------------------------*/
#define TEST_PAD 100u   /* bytes of the small buffer in front of each tested one */

/* Every 4-byte word differs (the mix can be undone), so bytes that land in the
 * wrong place are seen as well as bytes that are wrong. */
static void test_fill(uint8_t* p, size_t n, uint32_t seed)
{
    for (size_t i = 0; i < n; i++) {
        uint32_t h = (uint32_t)(i >> 2) ^ seed;
        h = (h ^ (h >> 16)) * 0x85EBCA6Bu;
        h = (h ^ (h >> 13)) * 0xC2B2AE35u;
        h ^= h >> 16;
        p[i] = (uint8_t)(h >> (8 * (i & 3)));
    }
}

static size_t test_count_wrong(const uint8_t* got, const uint8_t* want, size_t n, size_t* first)
{
    size_t wrong = 0;
    for (size_t i = 0; i < n; i++)
        if (got[i] != want[i] && wrong++ == 0)
            *first = i;
    return wrong;
}

/* The two parts change places on the way out and again on the way back, so the
 * copy offsets are tested too. */
static int test_copy(rsx_vk_device* vk, const rsx_vk_buffer buf[RSX_VK_MEM_USES], VkDeviceSize n)
{
    const VkDeviceSize split = (n / 3) | 1;
    const VkBufferCopy out[2] = { { 0, n - split, split }, { split, 0, n - split } };
    const VkBufferCopy back[2] = { { n - split, 0, split }, { 0, split, n - split } };
    rsx_vk_oneshot o;
    if (rsx_vk_oneshot_begin(vk, &o))
        return -1;
    /* No barrier for the upload: a submit makes earlier host writes visible. */
    vk->fn.vkCmdCopyBuffer(o.cmd, buf[RSX_VK_MEM_UPLOAD].handle, buf[RSX_VK_MEM_DEVICE].handle, 2, out);
    rsx_vk_cmd_buffer_barrier(vk, o.cmd, &buf[RSX_VK_MEM_DEVICE],
                              VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    vk->fn.vkCmdCopyBuffer(o.cmd, buf[RSX_VK_MEM_DEVICE].handle, buf[RSX_VK_MEM_READBACK].handle, 2, back);
    rsx_vk_cmd_buffer_barrier(vk, o.cmd, &buf[RSX_VK_MEM_READBACK],
                              VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    return rsx_vk_oneshot_finish(vk, &o);
}

static int test_round(rsx_vk_memory* m, size_t n, uint32_t seed)
{
    static const char* const names[RSX_VK_MEM_USES] = { "device-local", "upload", "readback" };
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    rsx_vk_buffer pad[RSX_VK_MEM_USES] = {{0}}, buf[RSX_VK_MEM_USES] = {{0}};
    uint8_t pad_want[TEST_PAD], pad_got[TEST_PAD];
    uint8_t* want = (uint8_t*)malloc(n);
    uint8_t* got = (uint8_t*)malloc(n);
    size_t wrong, first = 0;
    int rc = -1;

    if (!want || !got) {
        VK_LOG("memory test: FAILED, out of memory\n");
        goto done;
    }
    memset(pad_want, 0xA5, sizeof pad_want);
    for (int u = 0; u < RSX_VK_MEM_USES; u++) {
        if (rsx_vk_buffer_make(m, TEST_PAD, usage, (rsx_vk_mem_use)u, &pad[u]) ||
            rsx_vk_buffer_make(m, n, usage, (rsx_vk_mem_use)u, &buf[u]) ||
            (pad[u].mapped && rsx_vk_buffer_write(m, &pad[u], 0, pad_want, TEST_PAD))) {
            VK_LOG("memory test: FAILED, no %s buffer\n", names[u]);
            goto done;
        }
        VK_LOG("memory test: %s buffer, %llu bytes, memory type %u (flags 0x%X), offset %llu of a %llu byte block\n",
               names[u], (unsigned long long)n, buf[u].block->type,
               (unsigned)m->props.memoryTypes[buf[u].block->type].propertyFlags,
               (unsigned long long)buf[u].offset, (unsigned long long)buf[u].block->size);
    }

    /* Readback starts as the exact opposite: every byte must count as wrong
     * before the copy, so old data or a blind compare cannot pass. */
    test_fill(want, n, seed);
    for (size_t i = 0; i < n; i++)
        got[i] = (uint8_t)~want[i];
    if (rsx_vk_buffer_write(m, &buf[RSX_VK_MEM_UPLOAD], 0, want, n) ||
        rsx_vk_buffer_write(m, &buf[RSX_VK_MEM_READBACK], 0, got, n) ||
        rsx_vk_buffer_read(m, &buf[RSX_VK_MEM_READBACK], 0, got, n)) {
        VK_LOG("memory test: FAILED, mapped access\n");
        goto done;
    }
    wrong = test_count_wrong(got, want, n, &first);
    if (wrong != n) {
        VK_LOG("memory test: FAILED, before the copy only %llu of %llu bytes differ\n",
               (unsigned long long)wrong, (unsigned long long)n);
        goto done;
    }

    if (test_copy(m->vk, buf, n) || rsx_vk_buffer_read(m, &buf[RSX_VK_MEM_READBACK], 0, got, n)) {
        VK_LOG("memory test: FAILED, copy or readback\n");
        goto done;
    }
    wrong = test_count_wrong(got, want, n, &first);
    if (wrong) {
        VK_LOG("memory test: FAILED, %llu of %llu bytes wrong, first at %llu: 0x%02X, must be 0x%02X\n",
               (unsigned long long)wrong, (unsigned long long)n, (unsigned long long)first,
               got[first], want[first]);
        goto done;
    }
    for (int u = 0; u < RSX_VK_MEM_USES; u++) {
        if (!pad[u].mapped)
            continue;
        if (rsx_vk_buffer_read(m, &pad[u], 0, pad_got, TEST_PAD) ||
            memcmp(pad_got, pad_want, TEST_PAD) != 0) {
            VK_LOG("memory test: FAILED, the buffer beside the %s buffer changed\n", names[u]);
            goto done;
        }
    }
    VK_LOG("memory test: %llu bytes compared after upload, device-local, readback: 0 wrong\n",
           (unsigned long long)n);
    rc = 0;

done:
    for (int u = 0; u < RSX_VK_MEM_USES; u++) {
        rsx_vk_buffer_free(m, &buf[u]);
        rsx_vk_buffer_free(m, &pad[u]);
    }
    free(want);
    free(got);
    return rc;
}

/* Everything was given back: each block is one free range again. */
static int test_blocks_whole(rsx_vk_memory* m, const char* test)
{
    int rc = 0;
    AcquireSRWLockExclusive(&m->lock);
    for (const rsx_vk_block* b = m->blocks; b && rc == 0; b = b->next)
        if (b->live || b->free_count != 1 || b->free[0].offset != 0 || b->free[0].size != b->size) {
            VK_LOG("%s test: FAILED, a block is not whole after freeing (type %u, %u in use, %u ranges)\n",
                   test, b->type, b->live, b->free_count);
            rc = -1;
        }
    ReleaseSRWLockExclusive(&m->lock);
    return rc;
}

int rsx_vk_memory_test(rsx_vk_memory* m)
{
    /* Odd sizes. The first shares a block, the second gets blocks of its own. */
    int rc = test_round(m, ((size_t)4 << 20) + 1237, 0x1B873593u);
    if (rc == 0)
        rc = test_round(m, ((size_t)36 << 20) + 4099, 0xE6546B64u);
    if (rc == 0)
        rc = test_blocks_whole(m, "memory");
    if (rc == 0)
        VK_LOG("memory test: PASSED on %s\n", m->vk->props.deviceName);
    fflush(stderr);
    return rc;
}

#define TEST_PARTS 6u   /* most mip levels x layers of a test texture */

/* One mip level of one layer in a buffer. */
typedef struct test_part {
    VkDeviceSize offset, pitch, row;   /* row: bytes without the padding */
    uint32_t     rows;
} test_part;

static void test_put_rows(uint8_t* dst, const test_part* to, const uint8_t* src, const test_part* from,
                          uint32_t parts, uint8_t flip)
{
    for (uint32_t i = 0; i < parts; i++)
        for (uint32_t y = 0; y < to[i].rows; y++) {
            uint8_t* d = dst + to[i].offset + y * to[i].pitch;
            const uint8_t* s = src + from[i].offset + y * from[i].pitch;
            for (size_t x = 0; x < (size_t)to[i].row; x++)
                d[x] = s[x] ^ flip;
        }
}

/* Pixel bytes only, not the padding. */
static size_t test_wrong_rows(const uint8_t* got, const uint8_t* want, const test_part* p,
                              uint32_t parts, size_t* first)
{
    size_t wrong = 0;
    for (uint32_t i = 0; i < parts; i++)
        for (uint32_t y = 0; y < p[i].rows; y++) {
            const size_t at = (size_t)(p[i].offset + y * p[i].pitch);
            size_t in_row = 0;
            const size_t n = test_count_wrong(got + at, want + at, (size_t)p[i].row, &in_row);
            if (n && !wrong)
                *first = at + in_row;
            wrong += n;
        }
    return wrong;
}

static int test_texture_copy(rsx_vk_device* vk, const rsx_vk_image* img, const rsx_vk_buffer* up,
                             const rsx_vk_buffer* back, uint32_t parts,
                             const VkBufferImageCopy* in, const VkBufferImageCopy* out)
{
    rsx_vk_oneshot o;
    if (rsx_vk_oneshot_begin(vk, &o))
        return -1;
    rsx_vk_cmd_image_layout(vk, o.cmd, img, NULL, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    rsx_vk_cmd_image_upload(vk, o.cmd, up, img, parts, in);
    /* By way of the layout a texture has while the game draws with it. */
    rsx_vk_cmd_image_layout(vk, o.cmd, img, NULL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    rsx_vk_cmd_image_layout(vk, o.cmd, img, NULL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    rsx_vk_cmd_image_readback(vk, o.cmd, img, back, parts, out);
    rsx_vk_cmd_buffer_barrier(vk, o.cmd, back,
                              VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    return rsx_vk_oneshot_finish(vk, &o);
}

/* The two buffers have other offsets and row pitches, so a pitch that is wrong in
 * the same way twice is seen too. */
static int test_texture(rsx_vk_memory* m, const char* name, const rsx_vk_image_desc* d, uint32_t seed)
{
    const VkImageAspectFlags color = VK_IMAGE_ASPECT_COLOR_BIT;
    const uint32_t parts = d->mips * d->layers;
    test_part in[TEST_PARTS], out[TEST_PARTS];
    VkBufferImageCopy in_copy[TEST_PARTS], out_copy[TEST_PARTS];
    rsx_vk_image_desc pad_desc = *d;
    rsx_vk_image pad = {0}, img = {0};
    rsx_vk_buffer up = {0}, back = {0};
    uint8_t *sent = NULL, *want = NULL, *got = NULL;
    size_t in_size = 0, out_size, pixels = 0, wrong, all, first = 0;
    int rc = -1;

    if (parts == 0 || parts > TEST_PARTS) {
        VK_LOG("texture test: FAILED, %u parts\n", parts);
        return -1;
    }
    /* A small one first, so that the tested one is not at the start of a block. */
    pad_desc.width = pad_desc.height = 16;
    pad_desc.mips = pad_desc.layers = 1;
    if (rsx_vk_image_make(m, &pad_desc, &pad) || rsx_vk_image_make(m, d, &img)) {
        VK_LOG("texture test: FAILED, no %s image\n", name);
        goto done;
    }
    VK_LOG("texture test: %s, %ux%u, %u mips, %u layers, VkFormat %d, memory type %u, offset %llu of a %llu byte %s block\n",
           name, d->width, d->height, d->mips, d->layers, (int)img.format.format, img.block->type,
           (unsigned long long)img.offset, (unsigned long long)img.block->size,
           img.block->own ? "dedicated" : "shared");

    const uint32_t unit = img.format.block_bytes;
    out_size = 3u * unit;
    for (uint32_t i = 0; i < parts; i++) {
        rsx_vk_image_rows(&img, color, i % d->mips, &in[i].row, &in[i].rows);
        out[i] = in[i];
        in[i].offset = in_size;
        in[i].pitch = mem_align(in[i].row, 256) + 256;   /* as DirectX 12, and one step more */
        in_size += (size_t)(in[i].pitch * in[i].rows);
        out[i].offset = out_size;
        out[i].pitch = out[i].row + 7u * unit;
        out_size += (size_t)(out[i].pitch * out[i].rows);
        pixels += (size_t)(in[i].row * in[i].rows);
    }
    sent = (uint8_t*)malloc(in_size);
    want = (uint8_t*)malloc(out_size);
    got = (uint8_t*)malloc(out_size);
    if (!sent || !want || !got) {
        VK_LOG("texture test: FAILED, out of memory\n");
        goto done;
    }
    if (rsx_vk_buffer_make(m, in_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, RSX_VK_MEM_UPLOAD, &up) ||
        rsx_vk_buffer_make(m, out_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, RSX_VK_MEM_READBACK, &back)) {
        VK_LOG("texture test: FAILED, no buffers\n");
        goto done;
    }
    for (uint32_t i = 0; i < parts; i++)
        if (rsx_vk_image_region(&img, color, i % d->mips, i / d->mips, &up,
                                in[i].offset, in[i].pitch, &in_copy[i]) ||
            rsx_vk_image_region(&img, color, i % d->mips, i / d->mips, &back,
                                out[i].offset, out[i].pitch, &out_copy[i])) {
            VK_LOG("texture test: FAILED, no copy region\n");
            goto done;
        }

    /* Padding holds a pattern as well. Readback starts with the opposite of every
     * pixel byte, so old data cannot pass, and its padding must stay as it is. */
    test_fill(sent, in_size, seed);
    test_fill(want, out_size, ~seed);
    memcpy(got, want, out_size);
    test_put_rows(got, out, sent, in, parts, 0xFF);
    test_put_rows(want, out, sent, in, parts, 0);
    if (rsx_vk_buffer_write(m, &up, 0, sent, in_size) ||
        rsx_vk_buffer_write(m, &back, 0, got, out_size) ||
        rsx_vk_buffer_read(m, &back, 0, got, out_size)) {
        VK_LOG("texture test: FAILED, mapped access\n");
        goto done;
    }
    wrong = test_wrong_rows(got, want, out, parts, &first);
    if (wrong != pixels) {
        VK_LOG("texture test: FAILED, before the copy only %llu of %llu pixel bytes differ\n",
               (unsigned long long)wrong, (unsigned long long)pixels);
        goto done;
    }

    if (test_texture_copy(m->vk, &img, &up, &back, parts, in_copy, out_copy) ||
        rsx_vk_buffer_read(m, &back, 0, got, out_size)) {
        VK_LOG("texture test: FAILED, copy or readback\n");
        goto done;
    }
    all = test_count_wrong(got, want, out_size, &first);
    wrong = test_wrong_rows(got, want, out, parts, &first);
    if (all) {
        VK_LOG("texture test: FAILED, %llu of %llu pixel bytes and %llu padding bytes wrong, one at %llu: 0x%02X, must be 0x%02X\n",
               (unsigned long long)wrong, (unsigned long long)pixels, (unsigned long long)(all - wrong),
               (unsigned long long)first, got[first], want[first]);
        goto done;
    }
    VK_LOG("texture test: %s, %llu pixel bytes compared after upload, image, readback: 0 wrong\n",
           name, (unsigned long long)pixels);
    rc = 0;

done:
    rsx_vk_buffer_free(m, &back);
    rsx_vk_buffer_free(m, &up);
    rsx_vk_image_free(m, &img);
    rsx_vk_image_free(m, &pad);
    free(sent);
    free(want);
    free(got);
    return rc;
}

int rsx_vk_texture_test(rsx_vk_memory* m)
{
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                    VK_IMAGE_USAGE_SAMPLED_BIT;
    /* Odd sizes. The large one is more than half a block: it gets its own memory. */
    const rsx_vk_image_desc rgba = { DXGI_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D, 257, 131, 1, 3, 2, usage, 0 };
    const rsx_vk_image_desc large = { DXGI_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D, 3001, 2999, 1, 1, 1, usage, 0 };
    const rsx_vk_image_desc bc1 = { DXGI_FORMAT_BC1_UNORM, VK_IMAGE_TYPE_2D, 253, 131, 1, 2, 1, usage, 0 };
    int rc = test_texture(m, "RGBA", &rgba, 0x9E3779B1u);
    if (rc == 0)
        rc = test_texture(m, "large RGBA", &large, 0x27D4EB2Fu);
    if (rc == 0)
        rc = test_texture(m, "BC1", &bc1, 0x165667B1u);
    if (rc == 0)
        rc = test_blocks_whole(m, "texture");
    if (rc == 0)
        VK_LOG("texture test: PASSED on %s\n", m->vk->props.deviceName);
    fflush(stderr);
    return rc;
}
