/*
 * ps3recomp - texture packs (dump + replace), 2026-11-15
 *
 * LD_TEX_DUMP=<dir>: every distinct data texture the game uploads is written
 *   once as <dir>\<hash16hex>.png (RGBA8, top mip only).
 * LD_TEX_PACK=<dir>: a texture whose <hash16hex>.png is in <dir> (indexed once
 *   at start) is drawn from that file instead; any size, mips are generated.
 *   <hash16hex>.dds (DX10 header BC7_UNORM, or BC1/BC3; width and height
 *   multiples of 4; its own mips) is read as it is, with no decode: when both
 *   exist the .dds is used. The pack tool is my-changes\texpack-20261115\mkdds.py.
 *
 * The hash is XXH64 of the top mip's source bytes in guest memory, then the
 * base format, width, height (and the remap for formats whose decode bakes it
 * in), so it does not depend on the render scale, the address or the run.
 *
 * What a PNG holds:
 *   - DXT1/3/5: the stored channels (BC decoded); the game's channel remap is
 *     still applied by the sampler view, as for the original.
 *   - the other 8-bit formats: the RGBA the decoder produces (remap applied).
 * Both are uploaded as R8G8B8A8_UNORM, the same view domain as the original,
 * so gamma (applied by the shaders) is unchanged.
 * Not replaced (logged once each): cube maps, volumes, float, depth, X16, and
 * unnormalized-coordinate textures whose replacement is not the same size.
 */
#ifndef RSX_TEXPACK_H
#define RSX_TEXPACK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 0: neither switch set (every other call is then never made). */
int rsx_texpack_enabled(void);
int rsx_texpack_dump_on(void);
int rsx_texpack_pack_on(void);

/* rows of row_bytes each, stride bytes apart, plus the description. */
uint64_t rsx_texpack_hash(const uint8_t* src, uint32_t row_bytes, uint32_t rows, uint32_t stride,
                          uint32_t base_fmt, uint32_t w, uint32_t h, uint32_t remap);

/* A replacement's mip chain; valid until the next rsx_texpack_find.
 * fmt 0: RGBA8 (from a .png, mips made here); else the DXGI format of a .dds
 * (BC1/BC3/BC7, its own mips): w/h are then padded to 4 (block rows). */
typedef struct {
    uint32_t n;                 /* levels */
    uint32_t fmt;
    uint32_t w[16], h[16];
    uint32_t row_bytes[16], rows[16];
    const uint8_t* data[16];    /* tightly packed rows */
} rsx_texpack_image;

/* 1 and *out when the pack has this hash and it can be used. orig_mips: the
 * original's level count (the replacement gets that many plus one per 2x of
 * its scale). same_size_only: unnormalized coordinates (other sizes skipped).
 * max_bytes: the upload limit for the whole chain (halved until it fits). */
/* add 1: AddRef, 0: Release (the GPU texture is opaque here). */
typedef void (*rsx_texpack_ref_fn)(void* gpu, int add);
/* Either *gpu (a texture kept from an earlier upload, already AddRef'd for
 * the caller) or *out (pixels to upload; then call rsx_texpack_keep). */
int rsx_texpack_find(uint64_t hash, uint32_t orig_w, uint32_t orig_h, uint32_t orig_mips,
                     int same_size_only, uint64_t max_bytes, const rsx_texpack_image** out,
                     void** gpu, rsx_texpack_ref_fn ref);
/* LD_TEX_PACK_ASYNC=1: non-blocking variant. When the pack has `hash` but it is not
 * yet loaded, queues it onto background worker threads, sets *pending = 1 and returns 0
 * so the caller renders the original PS3 texture with zero stall and upgrades it once
 * rsx_texpack_async_pop() delivers the decoded chain. */
int rsx_texpack_find_ex(uint64_t hash, uint32_t orig_w, uint32_t orig_h, uint32_t orig_mips,
                        int same_size_only, uint64_t max_bytes, const rsx_texpack_image** out,
                        void** gpu, rsx_texpack_ref_fn ref, int* pending);
int rsx_texpack_async_on(void);
int rsx_texpack_async_ready(void);
uint64_t rsx_texpack_async_upload_budget(void);
int rsx_texpack_async_pop(uint64_t* hash, uint32_t* orig_w, uint32_t* orig_h, uint32_t* orig_mips,
                          const rsx_texpack_image** out, uint64_t* upload_bytes);
/* The texture made from *out: one reference is kept, the pixels are freed (gpu==NULL marks failed & frees mem). */
void rsx_texpack_keep(uint64_t hash, uint32_t orig_w, uint32_t orig_h, uint32_t orig_mips, void* gpu);
/* 1: a texture this module holds (its memory is counted by LD_TEX_PACK_MB, not by the
 * texture cache's LD_TEX_CACHE_MB budget). */
int rsx_texpack_owns(const void* gpu);

/* Dump (copies the pixels; written by a background thread). bc: 1/2/3 for
 * DXT1/DXT23/DXT45 blocks (bw*bh blocks, row by row), 0 for RGBA8 rows.
 * loc/off/frame: to stop dumping a texture rewritten every few frames. */
void rsx_texpack_dump(uint64_t hash, int bc, const uint8_t* data, uint32_t w, uint32_t h,
                      uint32_t loc, uint32_t off, uint32_t frame);

/* LD_TEX_PACK_ALT=<dir> (2026-12-10): second pictures for some pack textures (keyboard button icons).
 * LD_TEX_PACK_ALT2=<dir> (2026-12-17): third pictures (Xbox controller icons for automatic PS/Xbox/KB switching).
 * rsx_texpack_alt_count / alt2_count: how many in ALT / ALT2 (0: unused).
 * rsx_texpack_alt_set(0/1/2): show main (0), ALT (1, keyboard), or ALT2 (2, Xbox); every affected texture already
 * on the GPU is handed to fn with its new levels to be rewritten in place (fn returns 0 on mismatch). */
typedef int (*rsx_texpack_rewrite_fn)(void* gpu, const rsx_texpack_image* im);
int rsx_texpack_alt_count(void);
int rsx_texpack_alt2_count(void);
void rsx_texpack_alt_set(int want, uint64_t max_bytes, rsx_texpack_rewrite_fn fn);

/* Log once: a texture kind that is never replaced. */
void rsx_texpack_skip_note(const char* why, uint32_t base_fmt);

#ifdef __cplusplus
}
#endif

#endif
