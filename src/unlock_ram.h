/* RAM-only Unlock Everything & in-fight debug labels.
 *
 * When enabled, activates the in-RAM Copy-On-Write save sandbox BEFORE invoking
 * the retail developer unlock routine (sub_000158F0), so real SDMC saves are
 * never touched or overwritten.
 */
#ifndef DEFJAM_UNLOCK_RAM_H
#define DEFJAM_UNLOCK_RAM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void defjam_unlock_ram_init(void);
void defjam_unlock_ram_on_funccall(const char *text);
void defjam_unlock_ram_tick(void);

int  defjam_unlock_ram_is_enabled(void);
void defjam_unlock_ram_set_enabled(int on);
int  defjam_unlock_ram_is_tainted(void);
int  defjam_unlock_ram_is_ready(void);
uint32_t defjam_unlock_ram_save_writes(void);

int  defjam_dev_debug_is_enabled(void);
void defjam_dev_debug_set_enabled(int on);

#ifdef __cplusplus
}
#endif

#endif
