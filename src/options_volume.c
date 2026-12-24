/*
 * Apply saved music, effects and announcer volumes after loading Options/profile.
 *
 * Adapted from DefJamFFNY-recomp src/patches/options_volume.c.
 * DEFJAM_OPTIONS_VOLUME=0 leaves the original retail behavior (mixer stays at 0.85).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RECOMP_GENERATED_CODE
#include "recomp_funcs.h"
#include "options_volume.h"

extern void sub_00036940(void); /* music volume to the mixer (cdecl, 1 float 0..100) */
extern void sub_000334E0(void); /* effects volume */
extern void sub_00033550(void); /* announcer volume */

#define AUDIO_UP 0x2FB154u      /* 0x2FB148 + 3 * 4: what sub_00012CF0(3) reads */

static void call_cdecl_1f(void (*fn)(void), float value)
{
    uint32_t saved_eax = g_eax, saved_ecx = g_ecx, saved_edx = g_edx;
    uint32_t saved_ebx = g_ebx, saved_esi = g_esi, saved_edi = g_edi;
    uint32_t saved_esp = g_esp;
    uint32_t bits = 0;

    memcpy(&bits, &value, sizeof(bits));
    g_esp -= 8;
    MEM32(g_esp) = 0;       /* synthetic return address */
    MEM32(g_esp + 4) = bits;
    fn();
    g_esp = saved_esp;
    g_eax = saved_eax; g_ecx = saved_ecx; g_edx = saved_edx;
    g_ebx = saved_ebx; g_esi = saved_esi; g_edi = saved_edi;
}

void options_volume_after_load(uint32_t manager)
{
    const char *e = getenv("DEFJAM_OPTIONS_VOLUME");
    if ((e && *e == '0') || !manager || !MEM32(AUDIO_UP))
        return;

    void (*apply[3])(void) = { sub_00036940, sub_000334E0, sub_00033550 };
    static const char *const name[3] = { "music", "effects", "announcer" };
    static const uint32_t live[3] = { 0x34037Cu, 0x33EA54u, 0x33EC20u };

    for (int i = 0; i < 3; i++) {
        uint8_t v = MEM8(manager + 0x53u + (uint32_t)i);
        if (v > 100u)
            continue;
        call_cdecl_1f(apply[i], (float)v);
        fprintf(stderr, "[OPTIONS] %s volume %u from save (mixer %.2f)\n",
                name[i], v, (double)MEMF(live[i]));
    }
}
