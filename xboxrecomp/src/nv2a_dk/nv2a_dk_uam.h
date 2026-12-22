/*
 * nv2a_dk_uam.h -- C bridge to vendored patched uam (thirdparty/uam) with a
 * dedicated 8 MB stack compile thread and persistent DKSH disk cache.
 */
#ifndef NV2A_DK_UAM_H
#define NV2A_DK_UAM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Stage values matching uam::Stage */
#define NV2A_UAM_VERTEX   0
#define NV2A_UAM_FRAGMENT 4

int nv2a_dk_uam_init(const char *cache_path);
void nv2a_dk_uam_shutdown(void);

/* Look up shader by 64-bit key in cache, or compile GLSL via patched uam on
 * the 8 MB worker thread and append to disk cache. Caller frees *out_dksh
 * with free(). Returns 1 on success, 0 on failure. */
int nv2a_dk_uam_get_or_compile(uint64_t key, int stage, const char *glsl,
                               uint8_t **out_dksh, size_t *out_size);

/* Flush any newly compiled shaders to disk cache. */
void nv2a_dk_uam_flush_cache(void);

/* Returns 1 if key is already present in the in-memory DKSH cache. */
int nv2a_dk_uam_has_cached(uint64_t key);

typedef void (*nv2a_uam_cache_cb)(uint64_t key, int stage,
                                  const uint8_t *dksh, size_t size, void *ctx);

/* Iterate all valid entries currently loaded in the DKSH cache. */
void nv2a_dk_uam_foreach_cached(nv2a_uam_cache_cb cb, void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_DK_UAM_H */
