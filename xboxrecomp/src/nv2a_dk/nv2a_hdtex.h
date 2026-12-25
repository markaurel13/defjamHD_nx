/*
 * nv2a_hdtex.h -- XRTEX01-compatible HD texture pack loader for Switch/Deko3D.
 *
 * Compatible with DefJamFFNY-recomp / Thunderstore packs:
 *   sdmc:/switch/defjamx/mods/<pack>/manifest.ini
 *   sdmc:/switch/defjamx/mods/<pack>/textures/<sha256>.(dds|png)
 *
 * Supports:
 *   - Classic 2D DDS (BC1/DXT1, BC2/DXT3, BC3/DXT5) with mips -> native Maxwell
 *     compressed DkImageFormat (zero CPU decode, 4-8x less VRAM).
 *   - Straight-alpha RGBA8 PNG (via libpng) for unmodified Thunderstore packs.
 */
#ifndef NV2A_HDTEX_H
#define NV2A_HDTEX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NV2A_HDTEX_FMT_RGBA8 = 0,
    NV2A_HDTEX_FMT_BC1   = 1,
    NV2A_HDTEX_FMT_BC2   = 2,
    NV2A_HDTEX_FMT_BC3   = 3,
} Nv2aHdTexFormat;

typedef struct {
    Nv2aHdTexFormat format;
    uint32_t width;
    uint32_t height;
    uint32_t mip_count;
    uint8_t *data;      /* contiguous mip chain, caller frees via nv2a_hdtex_free_image */
    size_t   data_size;
    void    *alloc_ptr; /* underlying heap block if data is offset into it (zero-copy DDS) */
} Nv2aHdTexImage;

typedef struct {
    int32_t offset;   /* integer source texels relative to anchor origin */
    int     is_inner; /* 1 if "inner:<path>" (replaces anchor center in widescreen) */
    char   *path;     /* resolved full path on sdmc: */
} Nv2aHdWideSlab;

typedef struct {
    int                   is_stretch; /* 1 if "= stretch" */
    uint32_t              slab_count;
    const Nv2aHdWideSlab *slabs;
} Nv2aHdWideInfo;

/* Initialize pack scanner from mods directory (respects RECOMP_TEXTURE_ROOT,
 * RECOMP_TEXTURE_PACKS, DEFJAM_TEXTURE_PACKS, or auto-discovers all packs
 * under default_root). */
void nv2a_hdtex_init(const char *default_root);
void nv2a_hdtex_shutdown(void);

/* Nonzero when at least one HD texture entry is loaded in the manifest map. */
int nv2a_hdtex_enabled(void);
uint32_t nv2a_hdtex_entry_count(void);
uint32_t nv2a_hdtex_wide_count(void);
void nv2a_hdtex_stats(uint32_t *out_fighters, uint32_t *out_portraits,
                      uint32_t *out_tex, uint32_t *out_ui,
                      uint32_t *out_other, uint32_t *out_misses);

/* Compute the exact DefJamFFNY-recomp XRTEX01 SHA-256 identity (32 raw bytes).
 *   SHA256("XRTEX01\0" || LE32(format) || LE32(w) || LE32(h) ||
 *          LE32(pal_count) || LE32(row_texels) || base_bytes || palette_bgra)
 */
void nv2a_hdtex_hash(uint32_t format, uint32_t visible_w, uint32_t height,
                     uint32_t pal_count, uint32_t row_texels,
                     const uint8_t *base_bytes, size_t base_size,
                     const uint8_t *palette_bgra, size_t palette_size,
                     uint8_t out_hash[32]);

/* Strided variant: streams row_bytes per row (pitch >= row_bytes) directly into
 * SHA-256 without allocating a temporary tightly-packed buffer. */
void nv2a_hdtex_hash_strided(uint32_t format, uint32_t visible_w, uint32_t height,
                             uint32_t pal_count, uint32_t row_texels,
                             const uint8_t *base_bytes, uint32_t row_bytes, uint32_t pitch,
                             const uint8_t *palette_bgra, size_t palette_size,
                             uint8_t out_hash[32]);

/* O(1) manifest lookup (no disk I/O). Returns immutable path string or NULL. */
const char *nv2a_hdtex_find_path(const uint8_t hash[32]);
void nv2a_hdtex_note_hit(const char *path);
void nv2a_hdtex_note_miss(void);

/* Look up a texture hash in the loaded manifests and decode it (DDS preferred,
 * else PNG). Returns 1 and fills *out on hit, 0 on miss or decode error. */
int nv2a_hdtex_load(const uint8_t hash[32], Nv2aHdTexImage *out);
int nv2a_hdtex_load_path(const char *path, Nv2aHdTexImage *out);
void nv2a_hdtex_free_image(Nv2aHdTexImage *img);

/* Look up [wide] metadata (stretch or side/inner slabs) for an XRTEX01 hash. */
const Nv2aHdWideInfo *nv2a_hdtex_get_wide(const uint8_t hash[32]);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_HDTEX_H */
