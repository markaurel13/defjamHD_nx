/* Subtitles in every Story cutscene.
 * Adapted from DefJamFFNY-recomp/src/patches/subtitles.c.
 *
 * Enabled by default when DEFJAM_LANG_DIR is set or DEFJAM_ALL_SUBTITLES=1.
 * Set DEFJAM_ALL_SUBTITLES=0 to keep retail behavior (only cutscene 0 and French). */
#include "subtitles.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define RECOMP_GENERATED_CODE
#include "recomp_funcs.h"

static int s_sub_on = -1;

static int all_subtitles_on(void)
{
    if (s_sub_on < 0) {
        const char *env = getenv("DEFJAM_ALL_SUBTITLES");
        if (env && env[0]) {
            s_sub_on = (*env != '0') ? 1 : 0;
        } else {
            const char *lang = getenv("DEFJAM_LANG_DIR");
            s_sub_on = (lang && lang[0]) ? 1 : 0;
        }
    }
    return s_sub_on;
}

void defjam_subtitles_after_nis_setup(uint32_t state)
{
    static int logged;
    if (!state || !all_subtitles_on())
        return;
    if (MEM32(state + 8) == 0 && MEM32(state + 4) != 0) {
        MEM32(state + 8) = MEM32(state + 4);
        if (logged++ < 8)
            fprintf(stderr, "[LANG] cutscene subtitles shown (all_subtitles)\n");
    }
}
