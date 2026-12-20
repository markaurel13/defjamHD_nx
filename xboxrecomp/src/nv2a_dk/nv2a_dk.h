/*
 * nv2a_dk.h -- Bare-metal Deko3D renderer for the NV2A pushbuffer executor
 * on Nintendo Switch (Tegra X1 Maxwell).
 *
 * Uses vendored patched uam (thirdparty/uam) to compile NV2A vertex programs
 * and register combiners (via gl_vsh.c / gl_psh.c) directly into .dksh with
 * a persistent disk cache, eliminating Mesa/OpenGL overhead completely.
 *
 * Includes built-in XRTEX01 HD texture pack replacement (DDS BC1/BC2/BC3
 * native Maxwell compressed textures + PNG via libpng), compatible with
 * DefJamFFNY-recomp / Thunderstore packs.
 */
#ifndef NV2A_DK_H
#define NV2A_DK_H

#ifdef __cplusplus
extern "C" {
#endif

void nv2a_dk_install(void);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_DK_H */
