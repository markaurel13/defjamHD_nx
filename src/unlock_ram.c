/* RAM-only Unlock Everything & in-fight debug labels.
 *
 * Adapted from DefJamFFNY-recomp/src/patches/dev_unlock.c, upgraded with an
 * airtight in-RAM Copy-On-Write save sandbox (xbox_ram_save_enable in
 * xboxrecomp/src/kernel/kernel_file.c) so enabling Unlock Everything never
 * writes to or modifies real saves on the SD card.
 */
#include "unlock_ram.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RECOMP_GENERATED_CODE
#include "recomp_funcs.h"

extern void sub_000158F0(void); /* Retail dev unlock: all fighters, venues, 10,000 pts */

/* Implemented in xboxrecomp/src/kernel/kernel_file.c (weak fallbacks for non-POSIX). */
__attribute__((weak)) void xbox_ram_save_enable(int enable) { (void)enable; }
__attribute__((weak)) int  xbox_ram_save_is_enabled(void) { return 0; }
__attribute__((weak)) uint32_t xbox_ram_save_write_count(void) { return 0; }

#define DEBUG_FLAG_VA 0x0039C1DAu

static volatile int s_unlock_active = 0;
static volatile int s_unlock_pending = 0;
static volatile int s_ram_tainted = 0;
static volatile int s_dev_debug = 0;
static volatile int s_started = 0;
static unsigned long s_runs = 0;

void defjam_unlock_ram_init(void)
{
    const char *v = getenv("DEFJAM_UNLOCK_ALL");
    if (!v || !*v) v = getenv("RECOMP_UNLOCK_ALL");
    if (v && *v && strcmp(v, "0") != 0) {
        s_ram_tainted = 1;
        xbox_ram_save_enable(1);
        s_unlock_active = 1;
        s_unlock_pending = 1;
        fprintf(stderr, "[UNLOCK-RAM] Enabled via config/env (RAM sandbox active, SDMC saves protected)\n");
        fflush(stderr);
    } else {
        fprintf(stderr, "[UNLOCK-RAM] Disabled (normal SDMC saves)\n");
        fflush(stderr);
    }
    const char *d = getenv("RECOMP_DEV_DEBUG");
    if (d && *d && strcmp(d, "0") != 0) {
        s_dev_debug = 1;
    }
}

int defjam_unlock_ram_is_enabled(void)
{
    return s_unlock_active;
}

int defjam_unlock_ram_is_tainted(void)
{
    return s_ram_tainted || xbox_ram_save_is_enabled();
}

int defjam_unlock_ram_is_ready(void)
{
    return s_started;
}

uint32_t defjam_unlock_ram_save_writes(void)
{
    return xbox_ram_save_write_count();
}

void defjam_unlock_ram_set_enabled(int on)
{
    on = on ? 1 : 0;
    if (on) {
        /* Enable the Copy-On-Write RAM sandbox BEFORE any unlock touches the profile. */
        s_ram_tainted = 1;
        xbox_ram_save_enable(1);
        s_unlock_active = 1;
        s_unlock_pending = 1;
        fprintf(stderr, "[UNLOCK-RAM] Unlock Everything ON (pending next tick, sandbox=%d)\n",
                xbox_ram_save_is_enabled());
    } else {
        /* Stop re-running sub_000158F0, but KEEP the RAM sandbox active for the rest
         * of this session so a tainted RAM profile cannot leak to SDMC. */
        s_unlock_active = 0;
        s_unlock_pending = 0;
        fprintf(stderr, "[UNLOCK-RAM] Unlock Everything OFF (RAM sandbox stays active until restart)\n");
    }
    fflush(stderr);
}

int defjam_dev_debug_is_enabled(void)
{
    return s_dev_debug;
}

void defjam_dev_debug_set_enabled(int on)
{
    s_dev_debug = on ? 1 : 0;
    if (s_started)
        MEM8(DEBUG_FLAG_VA) = (uint8_t)s_dev_debug;
    fprintf(stderr, "[UNLOCK-RAM] In-fight debug labels %s\n", s_dev_debug ? "ON" : "OFF");
    fflush(stderr);
}

static void run_unlock_now(void)
{
    if (!s_ram_tainted) {
        s_ram_tainted = 1;
        xbox_ram_save_enable(1);
    }
    uint32_t saved_eax = g_eax, saved_ecx = g_ecx, saved_edx = g_edx;
    uint32_t saved_ebx = g_ebx, saved_esi = g_esi, saved_edi = g_edi;
    uint32_t saved_esp = g_esp;

    g_esp -= 4;
    MEM32(g_esp) = 0;
    sub_000158F0();

    g_esp = saved_esp;
    g_eax = saved_eax; g_ecx = saved_ecx; g_edx = saved_edx;
    g_ebx = saved_ebx; g_esi = saved_esi; g_edi = saved_edi;
    s_runs++;
    if (s_runs == 1 || s_runs == 10 || s_runs == 100) {
        fprintf(stderr, "[UNLOCK-RAM] sub_000158F0 run %lu (RAM writes intercepted: %u)\n",
                s_runs, xbox_ram_save_write_count());
        fflush(stderr);
    }
}

void defjam_unlock_ram_on_funccall(const char *text)
{
    if (!text) return;
    if (!s_started) {
        if (strstr(text, "Game.StartMainMenu")) {
            s_started = 1;
            return;
        }
        if (!strstr(text, "Control.GetScreenInfo(intMain/mainMenu."))
            return;
        s_started = 1;
    }
    if (s_dev_debug)
        MEM8(DEBUG_FLAG_VA) = 1;
    if (s_unlock_active && strncmp(text, "Control.GetScreenInfo(", 22) == 0) {
        s_unlock_pending = 0;
        run_unlock_now();
    }
}

void defjam_unlock_ram_tick(void)
{
    if (!s_started) return;
    if (s_dev_debug)
        MEM8(DEBUG_FLAG_VA) = 1;
    if (s_unlock_pending && s_unlock_active) {
        s_unlock_pending = 0;
        run_unlock_now();
    }
}
