/* Calling a translated game function from host code, on the game's own thread.
 * Adapted from DefJamFFNY-recomp/src/hooks/guest_call.h. */

#ifndef DEFJAM_GUEST_CALL_H
#define DEFJAM_GUEST_CALL_H

#include <stdint.h>
#include "recomp_types.h"

typedef struct GuestRegs {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    int fp_top;
} GuestRegs;

static inline void guest_regs_save(GuestRegs *r)
{
    r->eax = g_eax; r->ecx = g_ecx; r->edx = g_edx; r->ebx = g_ebx;
    r->esp = g_esp; r->ebp = g_ebp; r->esi = g_esi; r->edi = g_edi;
    r->fp_top = g_fp_top;
}

static inline void guest_regs_restore(const GuestRegs *r)
{
    g_eax = r->eax; g_ecx = r->ecx; g_edx = r->edx; g_ebx = r->ebx;
    g_esp = r->esp; g_ebp = r->ebp; g_esi = r->esi; g_edi = r->edi;
    g_fp_top = r->fp_top;
}

static inline uint32_t guest_call(void (*fn)(void), uint32_t ecx, int argc, const uint32_t *args)
{
    GuestRegs saved;
    uint32_t result;
    int i;

    guest_regs_save(&saved);
    for (i = argc - 1; i >= 0; i--) {
        g_esp -= 4;
        MEM32(g_esp) = args[i];
    }
    g_esp -= 4;
    MEM32(g_esp) = 0;               /* return address: returns to C, not guest */
    g_ecx = ecx;
    fn();
    result = g_eax;
    guest_regs_restore(&saved);
    return result;
}

#endif
