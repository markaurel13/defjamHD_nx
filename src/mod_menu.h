/* In-game Switch Mod Menu styled after DefJamFFNY-recomp's pc_ui_theme.cpp.
 * Toggle with L + R + Minus. Rendered on-demand into a 960x540 RGBA8 buffer.
 */
#ifndef DEFJAM_MOD_MENU_H
#define DEFJAM_MOD_MENU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOD_MENU_W 960
#define MOD_MENU_H 540

/* Record the launched NRO path so "Reiniciar juego" can relaunch via libnx. */
void defjam_mod_menu_set_nro_path(const char *path);
const char *defjam_mod_menu_get_nro_path(void);

/* Non-zero once the user confirmed "Sí" on the restart modal.
 * Handled on the main thread with ordered subsystem teardown. */
int defjam_mod_menu_restart_requested(void);

/* Load persisted settings from sdmc:/switch/defjamx/modmenu.cfg into env vars
 * before nv2a_dk / audio / clock init. */
void defjam_mod_menu_load_config(void);

/* Returns 1 when the Mod Menu overlay is open (also suppresses game pad input). */
int  defjam_mod_menu_is_open(void);

/* Returns 1 while the Mod Menu is open OR waiting for close button (B / -) release. */
int  defjam_mod_menu_blocks_input(void);
void defjam_mod_menu_notify_close_btns_released(void);

/* Poll Switch buttons/left stick every frame from nv2a_dk_present().
 * `buttons` = HidNpadButton bitmask, `lx`/`ly` = left stick (-32767..32767). */
void defjam_mod_menu_update(uint64_t buttons, int32_t lx, int32_t ly);

/* Render into internal 960x540 RGBA8 buffer if dirty.
 * Returns pointer to pixels when dirty (and clears dirty), else NULL. */
const uint32_t *defjam_mod_menu_render_if_dirty(void);

/* Force a full redraw next time the menu is open. */
void defjam_mod_menu_mark_dirty(void);

#ifdef __cplusplus
}
#endif

#endif
