/*
 * Widescreen (Hor+ 16:9) for Def Jam: Fight for NY (Switch / Deko3D).
 *
 * Adapted from DefJamFFNY-recomp/src/patches/widescreen.h (02-design.md).
 * The game keeps authoring in 640x480 coordinates; full-screen 3D views are
 * widened (Hor+) and sub-viewports + 2D batches are squeezed/anchored by
 * k = (4/3) / aspect so that presenting 640x480 across 1280x720 yields crisp,
 * undistorted native 16:9 with zero extra GPU fillrate cost.
 */
#ifndef DEFJAM_WIDESCREEN_H
#define DEFJAM_WIDESCREEN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WS_DESIGN_ASPECT   (4.0f / 3.0f)
#define WS_CUTSCENE_ASPECT (16.0f / 9.0f)
#define WS_MENU_LEFT_TAG   8192

/* Initialise once at startup (honours RECOMP_WIDESCREEN=0/1 and RECOMP_WS_ASPECT). */
float ws_init(void);

float ws_aspect(void);   /* output aspect (e.g. 16/9), or 0 when disabled */
float ws_k(void);        /* (4/3) / aspect (0.75 at 16:9), or 1 when disabled */
int   ws_is_enabled(void);
void  ws_set_enabled(int on);

/* Hor+ horizontal FOV expansion matching vertical extent of `from` at `to`. */
float ws_widen_fov(float fov_deg, float from, float to, float cap);

/* Guest hooks called from gen/ (recomp_0001.c, recomp_0011.c, recomp_0014.c, recomp_0015.c, recomp_0016.c, recomp_0045.c). */
void ws_apt_load_begin(uint32_t name);
void ws_apt_load_done(uint32_t apt);
void ws_view_params(uint32_t vp, uint32_t mode, uint32_t out_fov,
                    uint32_t out_aspect, uint32_t out_y, uint32_t out_height);
void ws_view_rect_enter(uint32_t esp);
void ws_fight_step(void);
void ws_match_update(uint32_t match_obj);
void ws_fight_tick(void);

/* Renderer configuration hooks (implemented in xboxrecomp/src/nv2a_dk/nv2a_dk.c and nv2a_pb_exec.c). */
void nv2a_ws_configure(float k, float hud_reach);
void nv2a_ws_hud_heartbeat(int bottom_rows);
void nv2a_ws_set_left_tag(float y_offset);
void nv2a_ws_set_side_fill(int on);

#ifdef __cplusplus
}
#endif

#endif /* DEFJAM_WIDESCREEN_H */
