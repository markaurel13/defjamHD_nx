/* Startup only: select Press Start instead of legal1 on the first front-end load.
 *
 * Adapted from DefJamFFNY-recomp src/patches/skip_intro.c.
 * Controlled by DEFJAM_SKIP_INTRO=1 (default: 0, keeps original movies).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define RECOMP_GENERATED_CODE
#include "recomp_funcs.h"
#include "skip_intro.h"

extern void sub_00055640(void); /* Controller.ControllerBootup, ret 8 */
extern void sub_0003DE20(void); /* AudioInit(full), cdecl */

void defjam_skip_intro_enter(void)
{
    static int selected;
    const char *env;
    uint32_t frontend = g_ecx;
    uint32_t eax, ecx, edx;

    if (selected)
        return;
    selected = 1;

    env = getenv("DEFJAM_SKIP_INTRO");
    if (!env || *env != '1')
        return;
    if (MEM32(frontend + 0x9Cu) != 0) {
        fprintf(stderr, "[STARTUP] skip_intro: first screen was not legal1; leaving unchanged\n");
        return;
    }

    eax = g_eax; ecx = g_ecx; edx = g_edx;
    g_esp -= 12;
    MEM32(g_esp) = 0;
    MEM32(g_esp + 4) = 0;
    MEM32(g_esp + 8) = 0;
    sub_00055640();
    g_eax = eax; g_ecx = ecx; g_edx = edx;

    g_esp -= 8;
    MEM32(g_esp) = 0;
    MEM32(g_esp + 4) = 1;
    sub_0003DE20();
    g_esp += 4;
    g_eax = eax; g_ecx = ecx; g_edx = edx;

    MEM32(frontend + 0x9Cu) = 1;
    fprintf(stderr, "[STARTUP] skip_intro: controller boot + full audio init; legal1 -> preStart\n");
}
