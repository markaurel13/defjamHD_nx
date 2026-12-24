/* HD created-fighter Story portraits (384x384 and 96x96).
 * Adapted from DefJamFFNY-recomp/src/hooks/fighter_portraits.h. */
#ifndef DEFJAM_FIGHTER_PORTRAITS_H
#define DEFJAM_FIGHTER_PORTRAITS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NV2A_PORTRAIT_SCALE 3

void defjam_portraits_init(const char *data_root);
void defjam_portrait_begin(uint32_t context, uint32_t descriptor);
void defjam_portrait_store(uint32_t edge, uint32_t indices_va, uint32_t palette_va);
int  defjam_portrait_lookup(uint32_t edge, const uint8_t *indices, const uint8_t *palette, uint8_t *out_rgba);

#ifdef __cplusplus
}
#endif

#endif
